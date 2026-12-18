/*
 * The dimmable light of the example entity set against a real MQTT broker.
 *
 * POSIX only.  The hq_homeassistant unit suite verifies the adapter against the
 * mqtt_app.h double; this suite verifies the same flow on the wire, with the
 * real adapter and the real MQTT client, against the plaintext Mosquitto the
 * broker harness starts on 127.0.0.1:1889 (see
 * scripts/validate_broker_integration_tests.sh):
 *
 *   1. discovery: the adapter publishes one document per entity of the platform
 *      entity set, and the `light` document is the dimmable one - it reads both
 *      `light.on` and `light.brightness` from the state document and commands
 *      them on `cmd/set_light` and `cmd/set_brightness` of the contract;
 *   2. command flow: the payload Home Assistant publishes (`ON` / `OFF`) and
 *      the brightness payload `{"brightness": N}` reach the registered handler,
 *      the answers arrive on `.../cmd/set_light/res` and
 *      `.../cmd/set_brightness/res`, and the device publishes the state it
 *      applied in the state document;
 *   3. out-of-bounds brightness: a value outside the documented range is
 *      rejected by the handler, the rejection arrives on
 *      `.../cmd/set_brightness/res`, and the device state does not move.
 *
 * The device under test always runs in a child process, so this suite keeps a
 * single Mongoose stack per process: the parent owns the observer (its own
 * mg_mgr and poll thread) and asserts, the child owns the adapter.
 *
 * With no broker at HQ_HA_LIGHT_BROKER_URL (default 127.0.0.1:1889) the suite
 * prints the reason and exits with code 77 (skip), so the harness reports NOT
 * RUN instead of passing silently.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cJSON.h"
#include "hq_integration.h"
#include "smart_home_entities.h"
#include "mongoose.h"
#include "mongoose_process.h"
#include "osal_task.h"
#include "unity.h"

#ifdef ESP_PLATFORM
#error "ha_broker_test.c targets POSIX only"
#endif

/* The harness starts a dedicated plaintext broker for this suite. Plain MQTT
 * keeps the case independent of the generated certificate set: the light
 * entity, not the PKI, is what it verifies (the mTLS suite owns that case). */
#define BROKER_PORT 1889
#define BROKER_URL_ENV "HQ_HA_LIGHT_BROKER_URL"
#define BROKER_URL_DEFAULT "mqtt://127.0.0.1:1889"
/** Exit code that tells the harness "no broker, nothing was verified". */
#define EXIT_SKIP 77

static const char *broker_url(void)
{
	const char *url = getenv(BROKER_URL_ENV);

	return (url != NULL && url[0] != '\0') ? url : BROKER_URL_DEFAULT;
}

/* Identity of the device under test.
 *
 * The id is generated per case instead of being a constant.  The broker of the
 * harness stays up for the whole suite (and a developer may even point the suite
 * at a broker that is not restarted at all), while the discovery documents, the
 * state and the availability are all retained: with one id shared by the cases,
 * the subscription of a case would be replayed the documents of the previous
 * one, and the broker could still hold the unreaped session of the killed device
 * and take over the fresh one mid-case.  A per-case id gives every case its own
 * topic namespace and its own session, so a case only ever sees what its own
 * device publishes.
 *
 * The site namespace stays at the integration default ("default"), so the topics
 * are exactly the ones the discovery documents advertise. */
#define DEVICE_ID_MAX_LEN 32
#define SITE_ID "default"

static char s_device_id[DEVICE_ID_MAX_LEN + 1u];

/* Number of cases started so far: it makes the device id of every case unique
 * within a run. */
static unsigned s_case_index;

/* Topic buffers, filled by build_topics() from the device id of the case. */
static char s_state_topic[256];
static char s_availability_topic[256];
static char s_light_discovery_topic[256];
static char s_uptime_discovery_topic[256];
static char s_online_discovery_topic[256];
static char s_set_light_topic[256];
static char s_set_light_result_topic[sizeof(s_set_light_topic) + 8];
static char s_set_brightness_topic[256];
static char s_set_brightness_result_topic[sizeof(s_set_brightness_topic) + 8];

#define STATE_TOPIC s_state_topic
#define AVAILABILITY_TOPIC s_availability_topic
#define LIGHT_DISCOVERY_TOPIC s_light_discovery_topic
#define UPTIME_DISCOVERY_TOPIC s_uptime_discovery_topic
#define ONLINE_DISCOVERY_TOPIC s_online_discovery_topic
#define SET_LIGHT_TOPIC s_set_light_topic
#define SET_LIGHT_RESULT_TOPIC s_set_light_result_topic
#define SET_BRIGHTNESS_TOPIC s_set_brightness_topic
#define SET_BRIGHTNESS_RESULT_TOPIC s_set_brightness_result_topic
#define OBSERVER_CLIENT_ID "hq-ha-light-observer"
/* Everything any case publishes: the cases narrow their assertions by the topic
 * of their own device anyway, and a constant filter keeps the observer's
 * subscription alive across the cases. */
#define OBSERVER_FILTER "#"

/** The platform brightness range (SMART_HOME_BRIGHTNESS_MAX). */
#define BRIGHTNESS_MAX SMART_HOME_BRIGHTNESS_MAX
/** Initial brightness of the device under test. */
#define DEVICE_INITIAL_BRIGHTNESS 50

#define TEST_WAIT_STEP_MS 25U
#define TEST_WAIT_TOTAL_MS 15000U

/** Enough for the discovery documents, the state publications and the results
 * of one case; a full buffer is a test failure, not a silent overwrite. */
#define OBSERVER_MAX_MESSAGES 64

/* ------------------------------------------------------------------------- */
/* Observer (parent process): its own mg_mgr + poll thread                    */
/* ------------------------------------------------------------------------- */

/** One message the observer received, with the topic it arrived on.
 *
 * The payload buffer has the bound of the MQTT client
 * (CONFIG_MQTT_APP_MESSAGE_MAX_LEN), so a discovery document that fits the
 * transport is recorded whole - a shorter record would turn a published
 * document into a parse failure here. */
typedef struct {
	char topic[192];
	char payload[1536];
} observer_message_t;

static struct mg_mgr s_obs_mgr;
static struct mg_connection *s_obs_nc;
static struct mg_connection *s_obs_listener;
static pthread_t s_obs_thread;
static bool s_obs_stop;
static bool s_obs_ready;

static volatile bool s_obs_connected;
static volatile bool s_obs_subscribe_sent;
static volatile bool s_obs_subscribed;
static volatile int s_message_count;

/* Number of messages the observer had recorded when the running case started.
 * The cases search from here, so nothing an earlier case published can satisfy
 * an assertion of this one.  The device id is unique per case as well (see
 * s_device_id), which keeps the retained documents of the earlier cases out of
 * this case's topics altogether. */
static volatile int s_case_base;

static observer_message_t s_messages[OBSERVER_MAX_MESSAGES];

/* One publish request at a time: the test thread only sets it, the poll thread
 * performs it. */
static volatile unsigned s_pub_requests;
static volatile unsigned s_pub_done;
static char s_pub_topic[192];
static char s_pub_payload[512];

static void observer_ev_handler(struct mg_connection *nc, int ev,
				void *ev_data);

static void observer_wake(void)
{
	if (s_obs_listener != NULL)
		mg_wakeup(&s_obs_mgr, s_obs_listener->id, NULL, 0);
}

static void observer_connect(void)
{
	struct mg_mqtt_opts opts;

	if (s_obs_nc != NULL) {
		(void)mg_mqtt_disconnect(s_obs_nc, NULL);
		s_obs_nc->is_draining = 1;
	}
	s_obs_nc = NULL;
	s_obs_connected = false;
	s_obs_subscribe_sent = false;
	s_obs_subscribed = false;

	memset(&opts, 0, sizeof(opts));
	opts.client_id = mg_str(OBSERVER_CLIENT_ID);
	opts.clean = true;
	opts.keepalive = 30;
	opts.version = 4;

	s_obs_nc = mg_mqtt_connect(&s_obs_mgr, broker_url(), &opts,
				   observer_ev_handler, NULL);
}

static void observer_ev_handler(struct mg_connection *nc, int ev, void *ev_data)
{
	switch (ev) {
	case MG_EV_CONNECT:
		/* Only an mqtts:// broker needs TLS here; the harness broker is
		 * plaintext and the PKI is the mTLS suite's case. */
		if (mg_url_is_ssl(broker_url())) {
			struct mg_tls_opts tls;

			memset(&tls, 0, sizeof(tls));
			tls.skip_verification = 1;
			mg_tls_init(nc, &tls);
		}
		break;

	case MG_EV_MQTT_CMD: {
		struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;

		if (mm->cmd == MQTT_CMD_CONNACK && mm->ack == 0)
			s_obs_connected = true;
		else if (mm->cmd == MQTT_CMD_SUBACK)
			s_obs_subscribed = true;
		break;
	}

	case MG_EV_MQTT_MSG: {
		struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;

		if (s_message_count < OBSERVER_MAX_MESSAGES) {
			observer_message_t *record =
				&s_messages[s_message_count];
			size_t topic_len = mm->topic.len < sizeof(record->topic) - 1 ?
						   mm->topic.len :
						   sizeof(record->topic) - 1;
			size_t payload_len =
				mm->data.len < sizeof(record->payload) - 1 ?
					mm->data.len :
					sizeof(record->payload) - 1;

			memcpy(record->topic, mm->topic.buf, topic_len);
			record->topic[topic_len] = '\0';
			memcpy(record->payload, mm->data.buf, payload_len);
			record->payload[payload_len] = '\0';
		}
		s_message_count++;
		break;
	}

	default:
		break;
	}
}

static void *observer_thread_fn(void *arg)
{
	(void)arg;
	memset(&s_obs_mgr, 0, sizeof(s_obs_mgr));
	mg_mgr_init(&s_obs_mgr);

	/* The listener is the thread's own control connection: mg_wakeup() on it
	 * is how the test thread hands work over to the poll thread. */
	s_obs_listener = mg_listen(&s_obs_mgr, "udp://127.0.0.1:0", NULL, NULL);
	s_obs_ready = true;
	if (s_obs_listener == NULL)
		return NULL;

	observer_connect();

	while (!s_obs_stop) {
		/* A SUBSCRIBE is only legal once the broker accepted the session. */
		if (s_obs_connected && !s_obs_subscribe_sent) {
			struct mg_mqtt_opts opts;

			memset(&opts, 0, sizeof(opts));
			opts.topic = mg_str(OBSERVER_FILTER);
			opts.qos = 1;
			(void)mg_mqtt_sub(s_obs_nc, &opts);
			s_obs_subscribe_sent = true;
		}

		if (s_pub_requests != s_pub_done) {
			struct mg_mqtt_opts opts;

			memset(&opts, 0, sizeof(opts));
			opts.topic = mg_str(s_pub_topic);
			opts.message = mg_str(s_pub_payload);
			opts.qos = 1;
			opts.version = 4;
			(void)mg_mqtt_pub(s_obs_nc, &opts);
			s_pub_done = s_pub_requests;
		}

		mg_mgr_poll(&s_obs_mgr, 20);
	}

	mg_mgr_free(&s_obs_mgr);
	return NULL;
}

static void observer_start(void)
{
	s_obs_stop = false;
	s_obs_ready = false;
	s_obs_connected = false;
	s_obs_subscribe_sent = false;
	s_obs_subscribed = false;
	s_message_count = 0;
	s_pub_requests = 0;
	s_pub_done = 0;
	s_case_base = -1;
	memset(s_messages, 0, sizeof(s_messages));

	if (pthread_create(&s_obs_thread, NULL, observer_thread_fn, NULL) != 0)
		return;
	while (!s_obs_ready)
		(void)osal_task_delay_ms(1);
}

static void observer_stop(void)
{
	if (!s_obs_stop) {
		s_obs_stop = true;
		(void)pthread_join(s_obs_thread, NULL);
	}
	s_obs_listener = NULL;
	s_obs_nc = NULL;
}

/** Wait until the observer is connected and its subscription is acknowledged,
 * the only state in which no publication of the device can be missed. */
static bool observer_wait_ready(void)
{
	uint32_t waited = 0;

	while (waited < TEST_WAIT_TOTAL_MS &&
	       (!s_obs_connected || !s_obs_subscribed)) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	return s_obs_connected && s_obs_subscribed;
}

/** Publish from the test thread: the poll thread performs it. */
static bool observer_publish(const char *topic, const char *payload)
{
	uint32_t waited = 0;

	(void)snprintf(s_pub_topic, sizeof(s_pub_topic), "%s", topic);
	(void)snprintf(s_pub_payload, sizeof(s_pub_payload), "%s", payload);
	s_pub_requests++;
	observer_wake();

	while (waited < TEST_WAIT_TOTAL_MS && s_pub_done != s_pub_requests) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	return s_pub_done == s_pub_requests;
}

/** Index of the first message on @p topic at or after @p start, or -1. */
static int find_message(const char *topic, int start)
{
	int count = s_message_count < OBSERVER_MAX_MESSAGES ?
			    s_message_count :
			    OBSERVER_MAX_MESSAGES;

	for (int index = start; index < count; index++) {
		if (strcmp(s_messages[index].topic, topic) == 0)
			return index;
	}
	return -1;
}

/** Wait until @p topic was received at or after @p start, for at most
 * @p timeout_ms. */
static int wait_message_ms(const char *topic, int start, uint32_t timeout_ms)
{
	uint32_t waited = 0;
	int index = find_message(topic, start);

	while (waited < timeout_ms && index < 0) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
		index = find_message(topic, start);
	}

	return index;
}

static int wait_message(const char *topic, int start)
{
	return wait_message_ms(topic, start, TEST_WAIT_TOTAL_MS);
}

/** Wait until @p topic was received with exactly @p payload at or after
 * @p start.
 *
 * The availability topic is retained, so a subscription also replays whatever a
 * previous (killed) session left behind: the case has to look for the message
 * it is waiting for, not for the first message on the topic. */
static int wait_message_payload_ms(const char *topic, const char *payload,
				   int start, uint32_t timeout_ms)
{
	uint32_t waited = 0;
	int count = s_message_count < OBSERVER_MAX_MESSAGES ?
			    s_message_count :
			    OBSERVER_MAX_MESSAGES;
	int index = -1;

	for (;;) {
		for (int candidate = start; candidate < count; candidate++) {
			if (strcmp(s_messages[candidate].topic, topic) == 0 &&
			    strcmp(s_messages[candidate].payload, payload) == 0) {
				index = candidate;
				break;
			}
		}
		if (index >= 0 || waited >= timeout_ms)
			break;

		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
		count = s_message_count < OBSERVER_MAX_MESSAGES ?
				s_message_count :
				OBSERVER_MAX_MESSAGES;
	}

	return index;
}

static int wait_message_payload(const char *topic, const char *payload,
				int start)
{
	return wait_message_payload_ms(topic, payload, start,
				       TEST_WAIT_TOTAL_MS);
}

/** Parse the payload of message @p index; the caller deletes it. */
static cJSON *message_document(int index)
{
	cJSON *document;

	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	document = cJSON_Parse(s_messages[index].payload);
	TEST_ASSERT_NOT_NULL_MESSAGE(document, s_messages[index].payload);

	return document;
}

static void assert_string_member(const cJSON *document, const char *key,
				 const char *expected)
{
	const cJSON *member =
		cJSON_GetObjectItemCaseSensitive(document, key);

	TEST_ASSERT_TRUE_MESSAGE(cJSON_IsString(member), key);
	TEST_ASSERT_EQUAL_STRING(expected, member->valuestring);
}

/** Value of the `light.<name>` member of a state document. */
static cJSON *light_member(const cJSON *document, const char *name)
{
	cJSON *light = cJSON_GetObjectItemCaseSensitive(document, "light");

	TEST_ASSERT_TRUE_MESSAGE(cJSON_IsObject(light), "state document light");
	return cJSON_GetObjectItemCaseSensitive(light, name);
}

/**
 * Wait until the device publishes the state it applied.
 *
 * The member to look for is given by its name and its expected value, never by
 * its position in the message stream: a case may trigger several state
 * publications (an on/off followed by a brightness, for example) and the
 * assertion is about the *content* Home Assistant would read.
 *
 * @return The message index, or -1 when the document never arrived.
 */
static int wait_state_with(const char *member, double expected, int start)
{
	uint32_t waited = 0;

	for (;;) {
		int count = s_message_count < OBSERVER_MAX_MESSAGES ?
				    s_message_count :
				    OBSERVER_MAX_MESSAGES;

		for (int index = start; index < count; index++) {
			cJSON *document;
			cJSON *value;
			bool match = false;

			if (strcmp(s_messages[index].topic, STATE_TOPIC) != 0)
				continue;

			document = cJSON_Parse(s_messages[index].payload);
			if (document == NULL)
				continue;
			value = cJSON_GetObjectItemCaseSensitive(
				cJSON_GetObjectItemCaseSensitive(document,
								"light"),
				member);
			if (strcmp(member, "on") == 0) {
				match = cJSON_IsBool(value) &&
					(cJSON_IsTrue(value) ? 1.0 : 0.0) ==
						expected;
			} else {
				match = cJSON_IsNumber(value) &&
					(double)value->valueint == expected;
			}
			cJSON_Delete(document);
			if (match)
				return index;
		}

		if (waited >= TEST_WAIT_TOTAL_MS)
			return -1;

		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
}

/* ------------------------------------------------------------------------- */
/* Device under test (child process)                                         */
/* ------------------------------------------------------------------------- */

/* The lamp of the device.  The handler runs in the MQTT event loop of the
 * child, so it only records the new state and asks the child's main loop to
 * publish it: a command callback must not call back into the integration API. */
static volatile bool s_lamp_on;
static volatile int s_lamp_brightness;
static volatile bool s_publish_requested;

#define CLIENT_READY_FD 3
#define CLIENT_ARG "light-client"

/* Absolute path of this binary (the harness runs the suite from the repository
 * root, and execv() must not depend on the inherited working directory). */
static char s_self_path[PATH_MAX];

static void device_publish_state(void)
{
	char document[192];

	/* The state document of the example entity set: the two members the
	 * dimmable light is discovered with, plus the sensor members. */
	(void)snprintf(document, sizeof(document),
		       "{\"light\":{\"on\":%s,\"brightness\":%d},"
		       "\"uptime_ms\":%u,\"state\":\"online\"}",
		       s_lamp_on ? "true" : "false", (int)s_lamp_brightness,
		       (unsigned)osal_task_get_time_ms());
	(void)hq_integration_publish_state(document);
}

static hq_integration_command_result_t
device_on_command(const hq_integration_command_t *command, char *response_json,
		  size_t response_size, void *user_data)
{
	cJSON *root;
	cJSON *member;
	bool on = false;
	int brightness = 0;

	(void)user_data;

	root = cJSON_Parse(command->payload_json);
	if (root == NULL)
		return HQ_INTEGRATION_COMMAND_UNHANDLED;

	if (strcmp(command->name, "set_light") == 0) {
		member = cJSON_GetObjectItemCaseSensitive(root, "payload");
		if (cJSON_IsString(member)) {
			/* What Home Assistant publishes on the command topic. */
			on = strcmp(member->valuestring, "ON") == 0;
		} else {
			member = cJSON_GetObjectItemCaseSensitive(root, "on");
			if (!cJSON_IsBool(member)) {
				(void)snprintf(response_json, response_size,
					       "{\"error\":\"missing on\"}");
				cJSON_Delete(root);
				return HQ_INTEGRATION_COMMAND_REJECTED;
			}
			on = cJSON_IsTrue(member);
		}

		s_lamp_on = on;
		/* Switching on a lamp that is at 0 restores the initial brightness: a
		 * light that is "on" at brightness 0 would look off. */
		if (on && s_lamp_brightness == 0)
			s_lamp_brightness = DEVICE_INITIAL_BRIGHTNESS;
		(void)snprintf(response_json, response_size,
			       "{\"on\":%s,\"brightness\":%d}",
			       on ? "true" : "false", (int)s_lamp_brightness);
		s_publish_requested = true;
		cJSON_Delete(root);
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	if (strcmp(command->name, "set_brightness") == 0) {
		member = cJSON_GetObjectItemCaseSensitive(root, "brightness");
		if (!cJSON_IsNumber(member)) {
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"missing brightness\"}");
			cJSON_Delete(root);
			return HQ_INTEGRATION_COMMAND_REJECTED;
		}

		brightness = member->valueint;
		if (brightness < 0 || brightness > BRIGHTNESS_MAX) {
			/* The device owns the range: the adapter forwards the
			 * payload unchecked and relays this answer unchanged. */
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"brightness out of "
				       "range\",\"max\":%d}",
				       BRIGHTNESS_MAX);
			cJSON_Delete(root);
			return HQ_INTEGRATION_COMMAND_REJECTED;
		}

		s_lamp_brightness = brightness;
		s_lamp_on = brightness > 0;
		(void)snprintf(response_json, response_size,
			       "{\"brightness\":%d,\"on\":%s}", brightness,
			       s_lamp_on ? "true" : "false");
		s_publish_requested = true;
		cJSON_Delete(root);
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	cJSON_Delete(root);
	return HQ_INTEGRATION_COMMAND_UNHANDLED;
}

/* Child role of a case: run the adapter of the device against the broker and
 * publish the state document whenever a command changed the lamp.  Return codes
 * instead of assertions: it is a separate process the parent asserts on. */
static int device_client_main(void)
{
	static const hq_integration_config_t config = {
		.credential = "",
		.device_name = "Lamp",
		.entities = smart_home_entities,
	.entity_count = SMART_HOME_ENTITY_COUNT,
	};
	hq_integration_config_t cfg = config;
	hq_integration_status_t status;
	uint32_t waited = 0;
	bool subscribed = false;
	bool ready = false;

	cfg.endpoint = broker_url();
	/* The parent picked the id of this case and built the topics from it. */
	cfg.integration_id = s_device_id;

	s_lamp_on = true;
	s_lamp_brightness = DEVICE_INITIAL_BRIGHTNESS;

	MongooseProcess_Init();
	ready = hq_integration_init(&cfg) == HQ_INTEGRATION_OK;

	/* READY means the session is up and the discovery documents are
	 * published; the command subscription only exists once a handler is
	 * registered and the transport is usable, so it is retried until the
	 * integration accepts it (hq_integration_on_command() reports
	 * ERR_TRANSPORT while the session is still coming up). */
	while (ready && waited < TEST_WAIT_TOTAL_MS) {
		if (!subscribed) {
			subscribed = hq_integration_on_command(
					     device_on_command, NULL) ==
				     HQ_INTEGRATION_OK;
		}
		if (subscribed &&
		    hq_integration_status(&status) == HQ_INTEGRATION_OK &&
		    status.connection == HQ_INTEGRATION_CONNECTION_READY) {
			break;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	ready = ready && subscribed;

	if (ready) {
		/* The parent waits for this document before it publishes a command,
		 * so the state its assertions read is the initial one. */
		device_publish_state();
	}

	(void)write(CLIENT_READY_FD, ready ? "1" : "0", 1);
	(void)close(CLIENT_READY_FD);

	if (!ready)
		return 2;

	/* Serve commands until the parent kills the process. */
	for (;;) {
		if (s_publish_requested) {
			s_publish_requested = false;
			device_publish_state();
		}
		(void)osal_task_delay_ms(20U);
	}

	return 3;
}

/** Spawns the device as a fresh process and waits until it is READY, subscribed
 * and has published its state document. */
static pid_t device_spawn(void)
{
	int ready_pipe[2];
	pid_t child;
	char answer = '0';
	ssize_t n;

	if (pipe(ready_pipe) != 0)
		return -1;

	child = fork();
	if (child < 0) {
		(void)close(ready_pipe[0]);
		(void)close(ready_pipe[1]);
		return -1;
	}

	if (child == 0) {
		char *const argv[] = { s_self_path, (char *)CLIENT_ARG, s_device_id,
				       NULL };

		(void)close(ready_pipe[0]);
		if (ready_pipe[1] != CLIENT_READY_FD) {
			if (dup2(ready_pipe[1], CLIENT_READY_FD) < 0)
				_exit(127);
			(void)close(ready_pipe[1]);
		}
		execv(s_self_path, argv);
		_exit(127);
	}

	(void)close(ready_pipe[1]);
	n = read(ready_pipe[0], &answer, 1);
	(void)close(ready_pipe[0]);

	if (n != 1 || answer != '1') {
		(void)kill(child, SIGKILL);
		(void)waitpid(child, NULL, 0);
		return -1;
	}

	return child;
}

static void device_kill(pid_t *child)
{
	if (*child <= 0)
		return;
	(void)kill(*child, SIGKILL);
	(void)waitpid(*child, NULL, 0);
	*child = -1;
}

/* ------------------------------------------------------------------------- */
/* Fixture                                                                    */
/* ------------------------------------------------------------------------- */

static pid_t s_device;

void setUp(void)
{
	s_device = -1;
	observer_start();
}

void tearDown(void)
{
	int waiting_from = s_message_count;

	device_kill(&s_device);

	/* The kill is unclean, so the broker publishes the availability will
	 * (`offline`) once it notices the dead session. Waiting for it is what
	 * makes the cases independent: every case connects with the same client
	 * id, and a connect that overtakes the broker's reaping of the previous
	 * session is answered with a takeover that closes the fresh connection
	 * and loses its first state publication. */
	(void)wait_message_payload_ms(AVAILABILITY_TOPIC, "offline",
				      waiting_from, TEST_WAIT_TOTAL_MS / 3u);

	observer_stop();
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                     */
/* ------------------------------------------------------------------------- */

/** Index of the state document the device of the running case published: the
 * last one recorded before the barrier of start_device(). */
static int s_initial_state;

static void next_device_id(void);

/** Start the observer's subscription and the device, and wait until the device
 * is READY and announced itself.
 *
 * The device publishes its state document only once its session is up, so
 * "READY, online and the initial state published" is exactly the point from
 * which no publication of the case can be missed. The device id is unique to the
 * case (s_device_id), so the topics are empty when the case starts and the first
 * message on each of them is this case's own. */
static void start_device(void)
{
	next_device_id();
	s_case_base = s_message_count;

	TEST_ASSERT_TRUE_MESSAGE(observer_wait_ready(),
				 "observer subscribed to the broker");
	s_device = device_spawn();
	TEST_ASSERT_TRUE_MESSAGE(s_device > 0,
				 "the device started its broker session");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message_payload(AVAILABILITY_TOPIC, "online", s_case_base),
		"the device announced itself on the availability topic");
	s_initial_state = wait_message(STATE_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, s_initial_state,
		"the device published its initial state document");
}

static void test_discovery_of_the_light_entity_on_the_wire(void)
{
	int index;
	cJSON *document;

	start_device();

	/* One document per entity of the example entity set, on the topics Home
	 * Assistant subscribes to. The topics carry nothing but this case's
	 * device, so the first message on each of them is its own. */
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(LIGHT_DISCOVERY_TOPIC, s_case_base),
		"the device described its light entity");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(UPTIME_DISCOVERY_TOPIC, s_case_base),
		"the device described its uptime sensor");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(ONLINE_DISCOVERY_TOPIC, s_case_base),
		"the device described its online binary sensor");

	/* The light document is the dimmable entity: both members of the state
	 * document are read with templates and both commands stay on the contract
	 * command namespace. */
	index = find_message(LIGHT_DISCOVERY_TOPIC, s_case_base);
	document = message_document(index);
	assert_string_member(document, "state_topic", STATE_TOPIC);
	assert_string_member(document, "state_value_template",
			     "{{ 'ON' if value_json.light.on else 'OFF' }}");
	assert_string_member(document, "brightness_state_topic", STATE_TOPIC);
	assert_string_member(document, "brightness_value_template",
			     "{{ value_json.light.brightness }}");
	assert_string_member(document, "brightness_command_topic",
			     SET_BRIGHTNESS_TOPIC);
	assert_string_member(document, "command_topic", SET_LIGHT_TOPIC);
	assert_string_member(document, "availability_topic", AVAILABILITY_TOPIC);
	TEST_ASSERT_EQUAL_INT(
		BRIGHTNESS_MAX,
		cJSON_GetObjectItemCaseSensitive(document, "brightness_scale")
			->valueint);
	cJSON_Delete(document);

	/* The device announced itself (start_device()) and its state document
	 * carries the members the templates read, so nothing shows up as unknown
	 * in Home Assistant. */
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload(AVAILABILITY_TOPIC, "online", s_case_base),
		"the device announced itself as online");

	document = message_document(s_initial_state);
	TEST_ASSERT_TRUE(cJSON_IsTrue(light_member(document, "on")));
	TEST_ASSERT_EQUAL_INT(DEVICE_INITIAL_BRIGHTNESS,
			      light_member(document, "brightness")->valueint);
	cJSON_Delete(document);
}

static void test_command_flow_switches_and_dims_the_light(void)
{
	int index;
	int off_index;
	int result_index;
	int state_index;
	cJSON *document;

	start_device();

	/* On/off: what Home Assistant publishes on the command topic of the light,
	 * and the answer on the result topic of the contract. */
	TEST_ASSERT_TRUE(observer_publish(SET_LIGHT_TOPIC, "OFF"));
	off_index = wait_message(SET_LIGHT_RESULT_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, off_index, "the light answered on .../cmd/set_light/res");
	document = message_document(off_index);
	TEST_ASSERT_TRUE(
		cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(document, "on")));
	cJSON_Delete(document);

	/* The device publishes the state it applied; Home Assistant reads the
	 * switch-off from `light.on`. */
	state_index = wait_state_with("on", 0.0, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, state_index, "the device published the applied state");

	/* ... and back on: the brightness of the lamp is preserved. */
	TEST_ASSERT_TRUE(observer_publish(SET_LIGHT_TOPIC, "ON"));
	result_index = wait_message(SET_LIGHT_RESULT_TOPIC, off_index + 1);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, result_index, "the light answered the switch-on command");
	document = message_document(result_index);
	TEST_ASSERT_TRUE(
		cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(document, "on")));
	TEST_ASSERT_EQUAL_INT(
		DEVICE_INITIAL_BRIGHTNESS,
		cJSON_GetObjectItemCaseSensitive(document, "brightness")->valueint);
	cJSON_Delete(document);

	state_index = wait_state_with("on", 1.0, state_index + 1);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, state_index, "the device published the switch-on state");

	/* Brightness: the payload of `brightness_command_template`. */
	TEST_ASSERT_TRUE(
		observer_publish(SET_BRIGHTNESS_TOPIC, "{\"brightness\": 42}"));
	index = wait_message(SET_BRIGHTNESS_RESULT_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the light answered on .../cmd/set_brightness/res");
	document = message_document(index);
	TEST_ASSERT_EQUAL_INT(
		42, cJSON_GetObjectItemCaseSensitive(document, "brightness")
			    ->valueint);
	TEST_ASSERT_TRUE(
		cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(document, "on")));
	cJSON_Delete(document);

	/* ... and the state document carries the applied brightness, which is what
	 * `brightness_value_template` reads. */
	state_index = wait_state_with("brightness", 42.0, state_index + 1);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, state_index, "the device published the applied brightness");
	document = message_document(state_index);
	TEST_ASSERT_EQUAL_INT(42, light_member(document, "brightness")->valueint);
	cJSON_Delete(document);
}

static void test_out_of_bounds_brightness_is_rejected_on_the_wire(void)
{
	static const char *const rejected[] = {
		"{\"brightness\": 101}",
		"{\"brightness\": -5}",
		"{\"brightness\": 65535}",
	};
	int index;
	int search_from;
	cJSON *document;

	start_device();
	search_from = s_case_base;

	for (size_t attempt = 0;
	     attempt < sizeof(rejected) / sizeof(rejected[0]); attempt++) {
		/* Every rejected command must be answered: a client that got no
		 * result could not tell a rejected value from a lost command. */
		int result_before = s_message_count;

		TEST_ASSERT_TRUE(
			observer_publish(SET_BRIGHTNESS_TOPIC, rejected[attempt]));
		index = wait_message(SET_BRIGHTNESS_RESULT_TOPIC, search_from);
		TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
			result_before, index,
			"the device answered the rejected brightness command");
		document = message_document(index);
		/* The rejection carries a reason Home Assistant can show; the device
		 * never silently clamps the value. */
		TEST_ASSERT_TRUE_MESSAGE(
			cJSON_IsString(cJSON_GetObjectItemCaseSensitive(document,
								      "error")),
			rejected[attempt]);
		TEST_ASSERT_NULL(
			cJSON_GetObjectItemCaseSensitive(document, "brightness"));
		cJSON_Delete(document);

		/* No rejected command moved the lamp: a rejection is not applied, so
		 * the device publishes no state document after it (the initial state
		 * of start_device() is the last one on the topic). */
		TEST_ASSERT_EQUAL_INT_MESSAGE(
			-1,
			wait_message_ms(STATE_TOPIC, s_initial_state + 1,
					TEST_WAIT_TOTAL_MS / 3u),
			"a rejected brightness command must not change the "
			"device state");

		search_from = index + 1;
	}
}

/* ------------------------------------------------------------------------- */
/* Runner                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * Fill the topic buffers from the device id of this run.
 *
 * The topics are exactly the ones the discovery documents advertise for
 * `hq/v1/<site>/<id>/...`, so the cases assert the wire format and not a copy of
 * it.
 */
static void build_topics(void)
{
	(void)snprintf(s_state_topic, sizeof(s_state_topic),
		       "hq/v1/" SITE_ID "/%s/state", s_device_id);
	(void)snprintf(s_availability_topic, sizeof(s_availability_topic),
		       "hq/v1/" SITE_ID "/%s/availability", s_device_id);
	(void)snprintf(s_light_discovery_topic, sizeof(s_light_discovery_topic),
		       "homeassistant/light/%s/light/config", s_device_id);
	(void)snprintf(s_uptime_discovery_topic,
		       sizeof(s_uptime_discovery_topic),
		       "homeassistant/sensor/%s/uptime/config", s_device_id);
	(void)snprintf(s_online_discovery_topic,
		       sizeof(s_online_discovery_topic),
		       "homeassistant/binary_sensor/%s/online/config",
		       s_device_id);
	(void)snprintf(s_set_light_topic, sizeof(s_set_light_topic),
		       "hq/v1/" SITE_ID "/%s/cmd/set_light", s_device_id);
	(void)snprintf(s_set_light_result_topic, sizeof(s_set_light_result_topic),
		       "%s/res", s_set_light_topic);
	(void)snprintf(s_set_brightness_topic, sizeof(s_set_brightness_topic),
		       "hq/v1/" SITE_ID "/%s/cmd/set_brightness", s_device_id);
	(void)snprintf(s_set_brightness_result_topic,
		       sizeof(s_set_brightness_result_topic), "%s/res",
		       s_set_brightness_topic);
}

/**
 * Pick the device id of the case that is about to start.
 *
 * The parent hands it to the device process (device_spawn()), so the two agree
 * on the topics; it is derived from the process id and the observation counter,
 * which makes it unique within a run and across concurrent runs of the suite.
 */
static void next_device_id(void)
{
	(void)snprintf(s_device_id, sizeof(s_device_id), "lamp%ld%03u",
		       (long)getpid(), (unsigned)(s_case_index % 1000u));
	s_case_index++;
	build_topics();
}

static bool broker_is_reachable(void)
{
	const char *url = broker_url();
	const char *scheme_end = strstr(url, "://");
	const char *host = scheme_end != NULL ? scheme_end + 3 : url;
	const char *port_sep = strrchr(host, ':');
	struct sockaddr_in addr;
	char host_buf[128];
	size_t host_len;
	int port = BROKER_PORT;
	int fd;

	if (port_sep != NULL) {
		port = atoi(port_sep + 1);
		host_len = (size_t)(port_sep - host);
	} else {
		host_len = strlen(host);
	}
	if (host_len >= sizeof(host_buf) || port <= 0)
		return false;
	memcpy(host_buf, host, host_len);
	host_buf[host_len] = '\0';

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return false;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, host_buf, &addr.sin_addr) != 1) {
		(void)close(fd);
		return false;
	}

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		(void)close(fd);
		return false;
	}

	(void)close(fd);
	return true;
}

int main(int argc, char *argv[])
{
	/* The device role of a case: a fresh process that runs the adapter with the
	 * device id the parent picked for it. */
	if (argc == 3 && strcmp(argv[1], CLIENT_ARG) == 0) {
		(void)snprintf(s_device_id, sizeof(s_device_id), "%s", argv[2]);
		build_topics();
		return device_client_main();
	}

	if (realpath(argv[0], s_self_path) == NULL) {
		fprintf(stderr, "cannot resolve the test binary path '%s': %s\n",
			argv[0], strerror(errno));
		return EXIT_FAILURE;
	}

	if (!broker_is_reachable()) {
		fprintf(stderr,
			"SKIP: no MQTT broker at %s (set " BROKER_URL_ENV
			" or start the harness broker "
			"scripts/validate_broker_integration_tests.sh) - the light "
			"entity test cannot run without one\n",
			broker_url());
		return EXIT_SKIP;
	}

	UNITY_BEGIN();
	RUN_TEST(test_discovery_of_the_light_entity_on_the_wire);
	RUN_TEST(test_command_flow_switches_and_dims_the_light);
	RUN_TEST(test_out_of_bounds_brightness_is_rejected_on_the_wire);
	return UNITY_END();
}
