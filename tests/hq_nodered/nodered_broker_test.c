/*
 * The Node-RED bridge (hq/v1 topic contract) against a real MQTT broker.
 *
 * POSIX only.  The hq_nodered unit suite verifies the adapter against the
 * mqtt_app.h double; this suite verifies the same session on the wire, with the
 * real component and the real MQTT client, against the plaintext Mosquitto the
 * broker harness starts on 127.0.0.1:1890 (see
 * scripts/validate_broker_integration_tests.sh):
 *
 *   1. connect: the device announces itself in the order a consumer needs it -
 *      `meta` (what the device is), `availability` = `online`, and the state
 *      document of its entity instances wrapped into the `state_payload`
 *      envelope of the contract;
 *   2. retention: a subscriber that connects afterwards receives all three
 *      documents again, marked as retained, which is what rebuilds the live
 *      view of Node-RED after a restart;
 *   3. the two ends of a session: an unclean loss is reported by the broker
 *      last will (`offline`, retained) and a clean hq_integration_deinit()
 *      publishes `offline` itself, without a will on top of it;
 *   4. child devices: two children behind the gateway with their own meta
 *      (`via` = gateway id), availability and state topics; a command is
 *      routed to the addressed child and answered on its result topic;
 *      removing a child publishes `offline` and clears its retained topics, so
 *      a new subscription no longer replays them.
 *
 * With `--acl` the suite runs one case instead, against a broker whose ACL
 * (nodered_acl.json) grants the prefixes of the gateway and two children only:
 * the commands of those children arrive, and the subscription of a child
 * outside the ACL is reported as refused.
 *
 * The device under test always runs in a child process, so this suite keeps a
 * single Mongoose stack per process: the parent owns the observer (its own
 * mg_mgr and poll thread) and asserts, the child owns the integration.
 *
 * With no broker at HQ_NODERED_BROKER_URL (default 127.0.0.1:1890) the suite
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
#include "mqtt_app.h"
#include "mongoose.h"
#include "mongoose_process.h"
#include "osal_task.h"
#include "unity.h"

#ifdef ESP_PLATFORM
#error "nodered_broker_test.c targets POSIX only"
#endif

/* The harness starts a dedicated plaintext broker for this suite. */
#define BROKER_PORT 1890
#define BROKER_URL_ENV "HQ_NODERED_BROKER_URL"
#define BROKER_URL_DEFAULT "mqtt://127.0.0.1:1890"
/** Exit code that tells the harness "no broker, nothing was verified". */
#define EXIT_SKIP 77

static const char *broker_url(void)
{
	const char *url = getenv(BROKER_URL_ENV);

	return (url != NULL && url[0] != '\0') ? url : BROKER_URL_DEFAULT;
}

/* Identity of the device under test.
 *
 * The id is generated per case: the broker of the harness stays up for the
 * whole suite, while `meta`, `availability` and `state` are retained. A per-case
 * id gives every case its own topic namespace and its own session, so a case
 * only ever sees what its own device published. The site namespace stays at the
 * integration default ("default"), so the topics are exactly the ones the
 * contract prescribes. */
#define DEVICE_ID_MAX_LEN 32
#define SITE_ID "default"

static char s_device_id[DEVICE_ID_MAX_LEN + 1u];

/** Number of cases started so far: it makes the device id of every case unique
 * within a run. */
static unsigned s_case_index;

/** Is the suite running its `--acl` case? */
static bool s_acl_case;

/* Topic buffers, filled by build_topics() from the device id of the case. */
static char s_meta_topic[192];
static char s_availability_topic[192];
static char s_state_topic[192];

#define META_TOPIC s_meta_topic
#define AVAILABILITY_TOPIC s_availability_topic
#define STATE_TOPIC s_state_topic
#define OBSERVER_CLIENT_ID "hq-nodered-observer"
/* Everything the devices of the site publish: the cases narrow their assertions
 * by the topics of their own device, and a constant filter keeps the observer's
 * subscription alive across the cases. */
#define OBSERVER_FILTER "hq/v1/" SITE_ID "/#"

#define TEST_WAIT_STEP_MS 25U
#define TEST_WAIT_TOTAL_MS 15000U
/** Window in which a clean shutdown must stay silent besides its own
 * `offline`: a will published on top of it would show up as another message. */
#define CLEAN_QUIET_WINDOW_MS 3000U

/** The state document the device under test publishes. */
#define DEVICE_STATE_DOCUMENT                                               \
	"{\"out1\":{\"on\":true,\"level\":42},\"in1\":{\"active\":false}}"
#define DEVICE_DEVICE_TYPE "er_multi_io"
#define DEVICE_CONTRACT_REV "3f9c1a02"
#define DEVICE_FW_VERSION "0.4.0"
#define DEVICE_NAME "Multi I/O node"
#define DEVICE_META_ENTITIES                                               \
	"[{\"id\":\"out1\",\"type\":\"output\",\"name\":\"Output 1\"},"    \
	"{\"id\":\"in1\",\"type\":\"input\",\"name\":\"Input 1\"}]"

/* Two children behind the gateway of the child-device case. */
#define CHILD_A_ID "node_a"
#define CHILD_B_ID "node_b"
#define CHILD_A_META_TOPIC \
	"hq/v1/" SITE_ID "/" CHILD_A_ID "/meta"
#define CHILD_A_AVAILABILITY_TOPIC \
	"hq/v1/" SITE_ID "/" CHILD_A_ID "/availability"
#define CHILD_A_STATE_TOPIC "hq/v1/" SITE_ID "/" CHILD_A_ID "/state"
#define CHILD_B_META_TOPIC \
	"hq/v1/" SITE_ID "/" CHILD_B_ID "/meta"
#define CHILD_B_AVAILABILITY_TOPIC \
	"hq/v1/" SITE_ID "/" CHILD_B_ID "/availability"
#define CHILD_B_STATE_TOPIC "hq/v1/" SITE_ID "/" CHILD_B_ID "/state"
#define CHILD_COMMAND_TOPIC(id, name) \
	"hq/v1/" SITE_ID "/" id "/cmd/" name
#define CHILD_COMMAND_RESULT_TOPIC(id, name) \
	CHILD_COMMAND_TOPIC(id, name) "/res"
#define CHILD_B_STATE_DOCUMENT \
	"{\"out1\":{\"on\":false},\"in1\":{\"active\":true}}"

/* The identities the ACL of the `--acl` case grants, and a child it does not. */
#define ACL_GATEWAY_ID "gw_acl"
#define ACL_UNLISTED_ID "node_x"

/** Enough for the announcements, the state publications and the replayed
 * retained messages of one case; a full buffer is a test failure, not a silent
 * overwrite. */
#define OBSERVER_MAX_MESSAGES 160

/* ------------------------------------------------------------------------- */
/* Observer (parent process): its own mg_mgr + poll thread                    */
/* ------------------------------------------------------------------------- */

/** One message the observer received, with the topic it arrived on and the
 * retain flag of its fixed header. */
typedef struct {
	char topic[192];
	char payload[1536];
	bool retain;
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

/* Number of messages the observer had recorded when the running case started:
 * the cases search from here, so nothing an earlier case published can satisfy
 * an assertion of this one. */
static volatile int s_case_base;

static observer_message_t s_messages[OBSERVER_MAX_MESSAGES];

/* Reconnect requests: the test thread sets them, the poll thread performs them
 * (the only thread that touches the manager). */
static volatile unsigned s_obs_reconnect_requests;
static volatile unsigned s_obs_reconnect_done;

/* One publish request at a time: the test thread sets it, the poll thread
 * performs it. */
static volatile unsigned s_pub_requests;
static volatile unsigned s_pub_done;
static char s_pub_topic[192];
static char s_pub_payload[512];

static void observer_ev_handler(struct mg_connection *nc, int ev,
				void *ev_data);

static void observer_wake(void)
{
	if (s_obs_listener != NULL) {
		mg_wakeup(&s_obs_mgr, s_obs_listener->id, NULL, 0);
	}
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
		/* The harness broker is plaintext; the PKI is another suite's
		 * case. */
		if (mg_url_is_ssl(broker_url())) {
			struct mg_tls_opts tls;

			memset(&tls, 0, sizeof(tls));
			tls.skip_verification = 1;
			mg_tls_init(nc, &tls);
		}
		break;

	case MG_EV_MQTT_CMD: {
		struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;

		if (mm->cmd == MQTT_CMD_CONNACK && mm->ack == 0) {
			s_obs_connected = true;
		} else if (mm->cmd == MQTT_CMD_SUBACK) {
			s_obs_subscribed = true;
		}
		break;
	}

	case MG_EV_MQTT_MSG: {
		struct mg_mqtt_message *mm = (struct mg_mqtt_message *)ev_data;

		if (s_message_count < OBSERVER_MAX_MESSAGES) {
			observer_message_t *record =
				&s_messages[s_message_count];
			size_t topic_len =
				mm->topic.len < sizeof(record->topic) - 1 ?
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
			/* A replayed retained message carries the retain bit of the
			 * fixed header; a live delivery has it cleared. */
			record->retain = mm->dgram.len > 0 &&
					 (((uint8_t)mm->dgram.buf[0]) & 0x01) != 0;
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
	if (s_obs_listener == NULL) {
		return NULL;
	}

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

		if (s_obs_reconnect_requests != s_obs_reconnect_done) {
			observer_connect();
			s_obs_reconnect_done = s_obs_reconnect_requests;
		}

		if (s_obs_connected && s_pub_requests != s_pub_done) {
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
	s_case_base = 0;
	s_obs_reconnect_requests = 0;
	s_obs_reconnect_done = 0;
	s_pub_requests = 0;
	s_pub_done = 0;
	memset(s_messages, 0, sizeof(s_messages));

	if (pthread_create(&s_obs_thread, NULL, observer_thread_fn, NULL) != 0) {
		return;
	}
	while (!s_obs_ready) {
		(void)osal_task_delay_ms(1);
	}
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

/**
 * Drop the observer's session and open a new one: only a new SUBSCRIBE makes
 * the broker replay the retained messages, which is what a Node-RED that starts
 * after the devices does.
 */
static bool observer_resubscribe(void)
{
	uint32_t waited = 0;

	s_obs_connected = false;
	s_obs_subscribe_sent = false;
	s_obs_subscribed = false;
	s_obs_reconnect_requests++;
	observer_wake();

	while (waited < TEST_WAIT_TOTAL_MS &&
	       (s_obs_reconnect_done != s_obs_reconnect_requests ||
		!s_obs_connected || !s_obs_subscribed)) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	return s_obs_reconnect_done == s_obs_reconnect_requests &&
	       s_obs_connected && s_obs_subscribed;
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

/** Number of messages recorded so far. */
static int recorded_messages(void)
{
	return s_message_count < OBSERVER_MAX_MESSAGES ? s_message_count :
							 OBSERVER_MAX_MESSAGES;
}

/** Index of the first message on @p topic at or after @p start, or -1. */
static int find_message(const char *topic, int start)
{
	int count = recorded_messages();

	for (int index = start; index < count; index++) {
		if (strcmp(s_messages[index].topic, topic) == 0) {
			return index;
		}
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
 * The availability topic is retained, so a subscription also replays what a
 * previous session left behind: a case looks for the message it is waiting for,
 * not for the first message on the topic. */
static int wait_message_payload_ms(const char *topic, const char *payload,
				   int start, uint32_t timeout_ms)
{
	uint32_t waited = 0;
	int index = -1;

	for (;;) {
		int count = recorded_messages();

		for (int candidate = start; candidate < count; candidate++) {
			if (strcmp(s_messages[candidate].topic, topic) == 0 &&
			    strcmp(s_messages[candidate].payload, payload) == 0) {
				index = candidate;
				break;
			}
		}
		if (index >= 0 || waited >= timeout_ms) {
			break;
		}

		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	return index;
}

static int wait_message_payload(const char *topic, const char *payload,
				int start)
{
	return wait_message_payload_ms(topic, payload, start,
				       TEST_WAIT_TOTAL_MS);
}

/** Count the messages received on @p topic at or after @p start. */
static int count_messages_on(const char *topic, int start)
{
	int count = 0;

	for (int index = find_message(topic, start); index >= 0;
	     index = find_message(topic, index + 1)) {
		count++;
	}

	return count;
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
	const cJSON *member = cJSON_GetObjectItemCaseSensitive(document, key);

	TEST_ASSERT_TRUE_MESSAGE(cJSON_IsString(member), key);
	TEST_ASSERT_EQUAL_STRING(expected, member->valuestring);
}

/* ------------------------------------------------------------------------- */
/* Device under test (child process)                                         */
/* ------------------------------------------------------------------------- */

#define CLIENT_READY_FD 3
#define CLIENT_GO_FD 4
#define CLIENT_ARG "nodered-client"

/* Absolute path of this binary (the harness runs the suite from the repository
 * root, and execv() must not depend on the inherited working directory). */
static char s_self_path[PATH_MAX];

typedef enum {
	CLIENT_HOLD = 0, /* keeps the session until the parent kills it */
	CLIENT_CLEAN, /* hq_integration_deinit() on the parent's go-ahead */
	CLIENT_CHILDREN, /* two children; remove the second on the go-ahead */
	CLIENT_RECONNECT, /* two children; reconnect the transport on go-ahead */
	CLIENT_ACL /* two granted children and one the ACL does not list */
} client_mode_t;

static hq_integration_command_result_t
broker_child_command(const char *device_id,
		     const hq_integration_command_t *command,
		     char *response_json, size_t response_size, void *user_data)
{
	(void)user_data;

	(void)snprintf(response_json, response_size,
		       "{\"device\":\"%s\",\"name\":\"%s\"}", device_id,
		       command->name);
	return HQ_INTEGRATION_COMMAND_ACCEPTED;
}

/** Bring one child online and publish its state. The bounded command queue of
 * the client refuses a publication while the announcements still fill it, so
 * each call is repeated until the transport takes it. */
static bool device_set_up_child(const char *id, const char *state)
{
	for (uint32_t waited = 0; waited < TEST_WAIT_TOTAL_MS;
	     waited += TEST_WAIT_STEP_MS) {
		if (hq_integration_set_child_online(id, true) ==
			    HQ_INTEGRATION_OK &&
		    hq_integration_publish_child_state(id, state) ==
			    HQ_INTEGRATION_OK) {
			return true;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
	}
	return false;
}

/** Add the two children of the child-device case and announce them. */
static bool device_add_children(void)
{
	hq_integration_child_t first = {
		.id = CHILD_A_ID,
		.name = "Node A",
		.device_type = DEVICE_DEVICE_TYPE,
		.contract_rev = DEVICE_CONTRACT_REV,
		.fw_version = DEVICE_FW_VERSION,
		.meta_entities_json = DEVICE_META_ENTITIES,
	};
	hq_integration_child_t second = {
		.id = CHILD_B_ID,
		.name = "Node B",
		.device_type = DEVICE_DEVICE_TYPE,
		.contract_rev = DEVICE_CONTRACT_REV,
		.fw_version = DEVICE_FW_VERSION,
		.meta_entities_json = DEVICE_META_ENTITIES,
	};

	if (hq_integration_on_child_command(broker_child_command, NULL) !=
	    HQ_INTEGRATION_OK) {
		return false;
	}
	if (hq_integration_add_child(&first) != HQ_INTEGRATION_OK ||
	    hq_integration_add_child(&second) != HQ_INTEGRATION_OK) {
		return false;
	}
	return device_set_up_child(CHILD_A_ID, DEVICE_STATE_DOCUMENT) &&
	       device_set_up_child(CHILD_B_ID, CHILD_B_STATE_DOCUMENT);
}

/** Add a child the broker ACL does not list, wait for the refusal to show up
 * in the status and report its count in the state document of the gateway. */
static bool device_add_unlisted_child(void)
{
	hq_integration_child_t unlisted = {
		.id = ACL_UNLISTED_ID,
		.name = "Unlisted node",
		.meta_entities_json = DEVICE_META_ENTITIES,
	};
	hq_integration_status_t status;
	char state[64];
	uint32_t waited = 0;

	if (hq_integration_add_child(&unlisted) != HQ_INTEGRATION_OK) {
		return false;
	}
	do {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
		if (hq_integration_status(&status) != HQ_INTEGRATION_OK) {
			return false;
		}
	} while (status.refused_subscriptions == 0u &&
		 waited < TEST_WAIT_TOTAL_MS);

	(void)snprintf(state, sizeof(state), "{\"acl\":{\"refused\":%u}}",
		       (unsigned)status.refused_subscriptions);
	for (waited = 0; waited < TEST_WAIT_TOTAL_MS;
	     waited += TEST_WAIT_STEP_MS) {
		if (hq_integration_publish_state(state) == HQ_INTEGRATION_OK) {
			return true;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
	}
	return false;
}

/* Child role: run the integration against the broker, publish the state
 * document, report readiness and then end the session as requested. Uses return
 * codes, not assertions: it is a separate process the parent asserts on. */
static int device_client_main(const char *device_id, const char *mode)
{
	hq_integration_config_t cfg;
	hq_integration_status_t status;
	char byte = 0;
	uint32_t waited = 0;
	bool ready;

	memset(&cfg, 0, sizeof(cfg));
	cfg.endpoint = broker_url();
	cfg.integration_id = device_id;
	cfg.credential = "";
	cfg.device_name = DEVICE_NAME;
	cfg.device_type = DEVICE_DEVICE_TYPE;
	cfg.contract_rev = DEVICE_CONTRACT_REV;
	cfg.fw_version = DEVICE_FW_VERSION;
	cfg.meta_entities_json = DEVICE_META_ENTITIES;

	MongooseProcess_Init();
	ready = hq_integration_init(&cfg) == HQ_INTEGRATION_OK;

	/* READY means the session is up and `meta` is published; the state
	 * document follows it. */
	while (ready && waited < TEST_WAIT_TOTAL_MS) {
		if (hq_integration_status(&status) == HQ_INTEGRATION_OK &&
		    status.connection == HQ_INTEGRATION_CONNECTION_READY) {
			break;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	ready = ready && status.connection == HQ_INTEGRATION_CONNECTION_READY;

	if (ready) {
		ready = hq_integration_publish_state(DEVICE_STATE_DOCUMENT) ==
			HQ_INTEGRATION_OK;
	}
	if (ready &&
	    (strcmp(mode, "children") == 0 ||
	     strcmp(mode, "reconnect") == 0 || strcmp(mode, "acl") == 0)) {
		ready = device_add_children();
	}
	if (ready && strcmp(mode, "acl") == 0) {
		ready = device_add_unlisted_child();
	}

	(void)write(CLIENT_READY_FD, ready ? "1" : "0", 1);
	(void)close(CLIENT_READY_FD);

	/* The parent's subscription is in place before the session ends: wait for
	 * its go-ahead. */
	(void)read(CLIENT_GO_FD, &byte, 1);
	(void)close(CLIENT_GO_FD);

	if (!ready) {
		return 2;
	}

	if (strcmp(mode, "children") == 0) {
		(void)hq_integration_remove_child(CHILD_B_ID);
	}

	if (strcmp(mode, "reconnect") == 0) {
		/* Reopen the transport while the integration keeps its children
		 * and their cached state: every child has to be announced again,
		 * and the periodic retry timer of the integration flushes what
		 * the bounded command queue of the connect callback could not
		 * carry. */
		mqtt_app_deinit();
		mqtt_app_init();
		waited = 0;
		ready = false;
		while (waited < TEST_WAIT_TOTAL_MS) {
			if (hq_integration_status(&status) == HQ_INTEGRATION_OK &&
			    status.connection ==
				    HQ_INTEGRATION_CONNECTION_READY) {
				ready = true;
				break;
			}
			(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
			waited += TEST_WAIT_STEP_MS;
		}
		if (!ready) {
			return 4;
		}
	}

	if (strcmp(mode, "clean") == 0) {
		/* Publishes `offline` itself and sends the DISCONNECT that keeps the
		 * broker from publishing the will. */
		hq_integration_deinit();
		MongooseProcess_Deinit();
		return 0;
	}

	/* Hold the session: the parent kills the process for the unclean case. */
	for (;;) {
		(void)osal_task_delay_ms(100U);
	}

	return 3;
}

/** Spawns the device as a fresh process and waits until it is READY and has
 * published its state document. The go-ahead descriptor is handed back so the
 * caller releases the device only when its assertions are done. */
static pid_t device_spawn(client_mode_t mode, int *go_fd_out)
{
	int ready_pipe[2];
	int go_pipe[2];
	pid_t child;
	char answer = '0';
	ssize_t n;
	const char *mode_arg = mode == CLIENT_CLEAN ? "clean" :
			       mode == CLIENT_CHILDREN ? "children" :
			       mode == CLIENT_RECONNECT ? "reconnect" :
			       mode == CLIENT_ACL	? "acl" :
							  "hold";

	if (pipe(ready_pipe) != 0) {
		return -1;
	}
	if (pipe(go_pipe) != 0) {
		(void)close(ready_pipe[0]);
		(void)close(ready_pipe[1]);
		return -1;
	}

	child = fork();
	if (child < 0) {
		(void)close(ready_pipe[0]);
		(void)close(ready_pipe[1]);
		(void)close(go_pipe[0]);
		(void)close(go_pipe[1]);
		return -1;
	}

	if (child == 0) {
		/* Fresh image: the parent's observer thread and transport session
		 * never leak into the device process. */
		char *const argv[] = { s_self_path, (char *)CLIENT_ARG,
				       s_device_id, (char *)mode_arg, NULL };

		(void)close(ready_pipe[0]);
		(void)close(go_pipe[1]);
		if (ready_pipe[1] != CLIENT_READY_FD) {
			if (dup2(ready_pipe[1], CLIENT_READY_FD) < 0) {
				_exit(127);
			}
			(void)close(ready_pipe[1]);
		}
		if (go_pipe[0] != CLIENT_GO_FD) {
			if (dup2(go_pipe[0], CLIENT_GO_FD) < 0) {
				_exit(127);
			}
			(void)close(go_pipe[0]);
		}
		execv(s_self_path, argv);
		_exit(127);
	}

	(void)close(ready_pipe[1]);
	(void)close(go_pipe[0]);

	n = read(ready_pipe[0], &answer, 1);
	(void)close(ready_pipe[0]);
	if (n != 1 || answer != '1') {
		(void)close(go_pipe[1]);
		(void)kill(child, SIGKILL);
		(void)waitpid(child, NULL, 0);
		return -1;
	}

	*go_fd_out = go_pipe[1];
	return child;
}

static void device_go(int go_fd)
{
	(void)write(go_fd, "g", 1);
	(void)close(go_fd);
}

static void device_kill(pid_t *child)
{
	if (*child <= 0) {
		return;
	}
	(void)kill(*child, SIGKILL);
	(void)waitpid(*child, NULL, 0);
	*child = -1;
}

/* ------------------------------------------------------------------------- */
/* Fixture                                                                    */
/* ------------------------------------------------------------------------- */

static pid_t s_device;

/** Pick the device id of the case that is about to start and build its
 * topics. The id is handed to the device process, so both agree on them. */
static void next_device_id(void)
{
	if (s_acl_case) {
		(void)snprintf(s_device_id, sizeof(s_device_id), "%s",
			       ACL_GATEWAY_ID);
	} else {
		(void)snprintf(s_device_id, sizeof(s_device_id),
			       "multiio%ld%03u", (long)getpid(),
			       (unsigned)(s_case_index % 1000u));
	}
	s_case_index++;
	(void)snprintf(s_meta_topic, sizeof(s_meta_topic),
		       "hq/v1/" SITE_ID "/%s/meta", s_device_id);
	(void)snprintf(s_availability_topic, sizeof(s_availability_topic),
		       "hq/v1/" SITE_ID "/%s/availability", s_device_id);
	(void)snprintf(s_state_topic, sizeof(s_state_topic),
		       "hq/v1/" SITE_ID "/%s/state", s_device_id);
}

/** Start the device of the case and wait until it announced itself. */
static void start_device(client_mode_t mode, int *go_fd)
{
	next_device_id();
	s_case_base = recorded_messages();

	TEST_ASSERT_TRUE_MESSAGE(observer_wait_ready(),
				 "observer subscribed to the broker");
	s_device = device_spawn(mode, go_fd);
	TEST_ASSERT_TRUE_MESSAGE(s_device > 0,
				 "the device started its broker session");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload(AVAILABILITY_TOPIC, "online", s_case_base),
		"the device announced itself on the availability topic");
}

void setUp(void)
{
	s_device = -1;
	observer_start();
}

void tearDown(void)
{
	int waiting_from = recorded_messages();

	device_kill(&s_device);
	/* The kill is unclean, so the broker publishes the availability will
	 * (`offline`) once it notices the dead session. Waiting for it is what
	 * makes the cases independent of the broker's reaping. */
	(void)wait_message_payload_ms(AVAILABILITY_TOPIC, "offline",
				      waiting_from, TEST_WAIT_TOTAL_MS / 3u);
	observer_stop();
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                      */
/* ------------------------------------------------------------------------- */

static void test_connect_publishes_meta_availability_and_state(void)
{
	int go_fd = -1;
	int meta_index;
	int availability_index;
	int state_index;
	cJSON *document;
	cJSON *entities;

	start_device(CLIENT_HOLD, &go_fd);
	device_go(go_fd);

	meta_index = wait_message(META_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, meta_index, "the device published its meta document");
	availability_index =
		wait_message_payload(AVAILABILITY_TOPIC, "online", s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, availability_index,
		"the device announced itself as online");
	state_index = wait_message(STATE_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, state_index, "the device published its state document");

	/* `meta` comes first: a consumer learns what the device is before
	 * anything it says changes. */
	TEST_ASSERT_LESS_THAN_MESSAGE(availability_index, meta_index,
				      "meta is published before availability");

	document = message_document(meta_index);
	TEST_ASSERT_EQUAL_INT(
		1, cJSON_GetObjectItemCaseSensitive(document, "v")->valueint);
	assert_string_member(document, "device_type", DEVICE_DEVICE_TYPE);
	assert_string_member(document, "contract_rev", DEVICE_CONTRACT_REV);
	assert_string_member(document, "fw_version", DEVICE_FW_VERSION);
	assert_string_member(document, "name", DEVICE_NAME);
	TEST_ASSERT_EQUAL_INT(
		2,
		cJSON_GetArraySize(
			cJSON_GetObjectItemCaseSensitive(document, "entities")));
	cJSON_Delete(document);

	/* The state document is the state_payload envelope of the contract, with
	 * the entity instances keyed by their contract identifiers. */
	document = message_document(state_index);
	TEST_ASSERT_EQUAL_INT(
		1, cJSON_GetObjectItemCaseSensitive(document, "v")->valueint);
	TEST_ASSERT_TRUE(cJSON_IsNumber(
		cJSON_GetObjectItemCaseSensitive(document, "ts")));
	TEST_ASSERT_TRUE(cJSON_IsFalse(
		cJSON_GetObjectItemCaseSensitive(document, "failsafe")));
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsObject(entities));
	TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(entities, "out1"), "on")));
	TEST_ASSERT_EQUAL_INT(
		42,
		cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(entities, "out1"),
			"level")
			->valueint);
	TEST_ASSERT_TRUE(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(entities, "in1"), "active")));
	cJSON_Delete(document);
}

static void test_the_documents_are_retained_for_a_new_subscriber(void)
{
	int go_fd = -1;
	int from;
	int meta_index;
	int availability_index;
	int state_index;

	start_device(CLIENT_HOLD, &go_fd);
	device_go(go_fd);

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(STATE_TOPIC, s_case_base),
		"the device published its state document");

	/* A consumer that starts after the device (a Node-RED restart) learns the
	 * device from the retained messages alone. */
	from = recorded_messages();
	TEST_ASSERT_TRUE_MESSAGE(observer_resubscribe(),
				 "observer subscribed again");

	meta_index = wait_message(META_TOPIC, from);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, meta_index, "the broker replayed the meta document");
	availability_index =
		wait_message_payload(AVAILABILITY_TOPIC, "online", from);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, availability_index,
		"the broker replayed the availability document");
	state_index = wait_message(STATE_TOPIC, from);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, state_index, "the broker replayed the state document");

	/* Only a retained publication is replayed, and it is marked as such. */
	TEST_ASSERT_TRUE_MESSAGE(s_messages[meta_index].retain,
				 "meta is retained");
	TEST_ASSERT_TRUE_MESSAGE(s_messages[availability_index].retain,
				 "availability is retained");
	TEST_ASSERT_TRUE_MESSAGE(s_messages[state_index].retain,
				 "state is retained");
}

static void test_unclean_loss_reports_offline_through_the_will(void)
{
	int go_fd = -1;
	int wstatus = 0;
	pid_t child;

	start_device(CLIENT_HOLD, &go_fd);
	device_go(go_fd);

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(STATE_TOPIC, s_case_base),
		"the device published its state document");

	/* Killing the process closes the session with no MQTT DISCONNECT, which a
	 * power cut, a panic or an RF loss never sends either: the only thing that
	 * can report the device gone is the broker last will. */
	child = s_device;
	TEST_ASSERT_EQUAL_INT(0, kill(child, SIGKILL));
	TEST_ASSERT_EQUAL_INT_MESSAGE(child, waitpid(child, &wstatus, 0),
				      "device process reaped");
	s_device = -1;
	TEST_ASSERT_TRUE_MESSAGE(
		WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGKILL,
		"the device died uncleanly (no clean shutdown)");

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload(AVAILABILITY_TOPIC, "offline", s_case_base),
		"the broker published the availability will");
}

static void test_clean_shutdown_publishes_offline_itself(void)
{
	int go_fd = -1;
	int wstatus = 0;
	int offline_index;

	start_device(CLIENT_CLEAN, &go_fd);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(STATE_TOPIC, s_case_base),
		"the device published its state document");

	device_go(go_fd);

	TEST_ASSERT_EQUAL_INT_MESSAGE(s_device, waitpid(s_device, &wstatus, 0),
				      "device process reaped");
	s_device = -1;
	TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0,
				 "the device shut down cleanly");

	/* hq_integration_deinit() publishes `offline` itself, because the MQTT
	 * DISCONNECT it sends suppresses the will. */
	offline_index =
		wait_message_payload(AVAILABILITY_TOPIC, "offline", s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, offline_index,
		"the clean shutdown published `offline` itself");

	/* The broker must not publish the will on top of that. */
	(void)osal_task_delay_ms(CLEAN_QUIET_WINDOW_MS);
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		2, count_messages_on(AVAILABILITY_TOPIC, s_case_base),
		"a clean shutdown must not make the broker publish the will");
}

static void command_envelope_for(char *out, size_t out_size,
				 const char *command_id, const char *corr_id,
				 const char *params)
{
	(void)snprintf(out, out_size,
		       "{\"v\":1,\"ts\":123,\"command_id\":\"%s\","
		       "\"corr_id\":\"%s\",\"expires_at\":9999999999,"
		       "\"params\":%s}",
		       command_id, corr_id, params != NULL ? params : "{}");
}

static void test_children_commands_and_removal(void)
{
	int go_fd = -1;
	char envelope[256];
	int index;
	int result_index;
	int removal_base;
	int from;
	cJSON *document;
	const cJSON *member;
	const cJSON *response;

	start_device(CLIENT_CHILDREN, &go_fd);

	/* Two children announce their retained documents under their own device
	 * namespace; meta names the gateway (`via`). */
	index = wait_message(CHILD_A_META_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the gateway published the meta of node_a");
	document = message_document(index);
	assert_string_member(document, "name", "Node A");
	assert_string_member(document, "via", s_device_id);
	cJSON_Delete(document);

	index = wait_message_payload(CHILD_A_AVAILABILITY_TOPIC, "online",
				     s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "node_a announced itself online");
	index = wait_message(CHILD_B_META_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the gateway published the meta of node_b");
	index = wait_message_payload(CHILD_B_AVAILABILITY_TOPIC, "online",
				     s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "node_b announced itself online");
	index = wait_message(CHILD_A_STATE_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the gateway published the state of node_a");
	document = message_document(index);
	TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(document, "entities"),
			"out1"),
		"on")));
	cJSON_Delete(document);
	index = wait_message(CHILD_B_STATE_TOPIC, s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the gateway published the state of node_b");

	/* A command for node_a is routed to node_a only and answered on its own
	 * result topic. */
	command_envelope_for(envelope, sizeof(envelope), "child-cmd-a",
			     "corr-a", "{\"on\":true}");
	TEST_ASSERT_TRUE(observer_publish(
		CHILD_COMMAND_TOPIC(CHILD_A_ID, "out1.set"), envelope));
	result_index =
		wait_message(CHILD_COMMAND_RESULT_TOPIC(CHILD_A_ID, "out1.set"),
			     s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, result_index, "node_a answered the command");
	document = message_document(result_index);
	member = cJSON_GetObjectItemCaseSensitive(document, "corr_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("corr-a", member->valuestring);
	TEST_ASSERT_TRUE(cJSON_IsTrue(
		cJSON_GetObjectItemCaseSensitive(document, "ok")));
	response = cJSON_GetObjectItemCaseSensitive(document, "response");
	TEST_ASSERT_TRUE(cJSON_IsObject(response));
	assert_string_member(response, "device", CHILD_A_ID);
	assert_string_member(response, "name", "out1.set");
	cJSON_Delete(document);
	TEST_ASSERT_EQUAL_INT(
		-1, find_message(CHILD_COMMAND_RESULT_TOPIC(CHILD_B_ID,
							   "out1.set"),
				 s_case_base));

	/* The same for node_b. */
	command_envelope_for(envelope, sizeof(envelope), "child-cmd-b",
			     "corr-b", "{\"ms\":250}");
	TEST_ASSERT_TRUE(observer_publish(
		CHILD_COMMAND_TOPIC(CHILD_B_ID, "out1.pulse"), envelope));
	result_index = wait_message(
		CHILD_COMMAND_RESULT_TOPIC(CHILD_B_ID, "out1.pulse"),
		s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, result_index, "node_b answered the command");
	document = message_document(result_index);
	member = cJSON_GetObjectItemCaseSensitive(document, "corr_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("corr-b", member->valuestring);
	response = cJSON_GetObjectItemCaseSensitive(document, "response");
	TEST_ASSERT_TRUE(cJSON_IsObject(response));
	assert_string_member(response, "device", CHILD_B_ID);
	assert_string_member(response, "name", "out1.pulse");
	cJSON_Delete(document);

	/* Removing node_b publishes `offline` and clears its retained topics. */
	removal_base = recorded_messages();
	device_go(go_fd);
	go_fd = -1;
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload_ms(CHILD_B_AVAILABILITY_TOPIC, "offline",
					removal_base, TEST_WAIT_TOTAL_MS),
		"the removed child was reported offline");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload_ms(CHILD_B_META_TOPIC, "", removal_base,
					TEST_WAIT_TOTAL_MS),
		"the meta of the removed child was cleared");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload_ms(CHILD_B_AVAILABILITY_TOPIC, "",
					removal_base, TEST_WAIT_TOTAL_MS),
		"the availability of the removed child was cleared");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload_ms(CHILD_B_STATE_TOPIC, "", removal_base,
					TEST_WAIT_TOTAL_MS),
		"the state of the removed child was cleared");

	/* A fresh subscription (a Node-RED restart) replays the retained
	 * documents of the gateway and node_a, and none of node_b's. */
	from = recorded_messages();
	TEST_ASSERT_TRUE_MESSAGE(observer_resubscribe(),
				 "observer subscribed again");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(META_TOPIC, from),
		"the retained meta of the gateway was replayed");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_A_META_TOPIC, from),
		"the retained meta of node_a was replayed");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload(CHILD_A_AVAILABILITY_TOPIC, "online",
				     from),
		"the retained availability of node_a was replayed");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_A_STATE_TOPIC, from),
		"the retained state of node_a was replayed");
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		-1, wait_message_ms(CHILD_B_META_TOPIC, from, 500u),
		"the retained meta of node_b was cleared");
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		-1,
		wait_message_ms(CHILD_B_AVAILABILITY_TOPIC, from, 500u),
		"the retained availability of node_b was cleared");
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		-1, wait_message_ms(CHILD_B_STATE_TOPIC, from, 500u),
		"the retained state of node_b was cleared");
}

/* A reconnect re-announces the gateway and every child from the connect
 * callback of the transport poll thread, where the bounded command queue
 * cannot drain until the callback returns. With two children that have cached
 * state the announcement needs nine publications (gateway meta, availability
 * and state plus three documents per child); the pending ones are retried by
 * the periodic timer of the integration until they fit, instead of being
 * dropped. */
static void test_children_are_reannounced_after_a_reconnect(void)
{
	int go_fd = -1;
	int base;
	int index;

	start_device(CLIENT_RECONNECT, &go_fd);

	/* The initial announcements of both children and their cached state
	 * are on the broker before the reconnect. */
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(STATE_TOPIC, s_case_base),
		"the gateway published its state");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_A_META_TOPIC, s_case_base),
		"node_a announced its meta");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_A_STATE_TOPIC, s_case_base),
		"node_a published its state");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_B_META_TOPIC, s_case_base),
		"node_b announced its meta");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_B_STATE_TOPIC, s_case_base),
		"node_b published its state");

	base = recorded_messages();
	device_go(go_fd);
	go_fd = -1;

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(META_TOPIC, base),
		"the gateway re-announced its meta");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message_payload_ms(AVAILABILITY_TOPIC, "online", base,
					   TEST_WAIT_TOTAL_MS),
		"the gateway re-announced its availability");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(STATE_TOPIC, base),
		"the gateway re-announced its state");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_A_META_TOPIC, base),
		"node_a re-announced its meta");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message_payload_ms(CHILD_A_AVAILABILITY_TOPIC, "online",
					   base, TEST_WAIT_TOTAL_MS),
		"node_a re-announced its availability");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_A_STATE_TOPIC, base),
		"node_a re-announced its state");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message(CHILD_B_META_TOPIC, base),
		"node_b re-announced its meta");
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, wait_message_payload_ms(CHILD_B_AVAILABILITY_TOPIC, "online",
					   base, TEST_WAIT_TOTAL_MS),
		"node_b re-announced its availability");
	index = wait_message(CHILD_B_STATE_TOPIC, base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index,
		"node_b re-announced the state that did not fit the first queue");
}

/* The broker refuses every filter outside the prefixes of the gateway and its
 * two listed children, as a deployment ACL does. */
static void test_child_commands_arrive_under_a_prefix_acl(void)
{
	int go_fd = -1;
	char envelope[256];
	int index;
	cJSON *document;

	start_device(CLIENT_ACL, &go_fd);

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message_payload(CHILD_A_AVAILABILITY_TOPIC, "online",
				     s_case_base),
		"node_a announced itself online");

	/* The last state document of the gateway carries the refusals. */
	do {
		index = wait_message(STATE_TOPIC, s_case_base);
		TEST_ASSERT_GREATER_OR_EQUAL(0, index);
		s_case_base = index + 1;
	} while (strstr(s_messages[index].payload, "\"refused\"") == NULL);
	TEST_ASSERT_NOT_NULL_MESSAGE(
		strstr(s_messages[index].payload, "\"refused\":1"),
		s_messages[index].payload);

	command_envelope_for(envelope, sizeof(envelope), "acl-cmd-a",
			     "corr-acl-a", "{\"on\":true}");
	TEST_ASSERT_TRUE(observer_publish(
		CHILD_COMMAND_TOPIC(CHILD_A_ID, "out1.set"), envelope));
	index = wait_message(CHILD_COMMAND_RESULT_TOPIC(CHILD_A_ID, "out1.set"),
			     s_case_base);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index,
					     "node_a answered the command");
	document = message_document(index);
	assert_string_member(document, "corr_id", "corr-acl-a");
	cJSON_Delete(document);

	command_envelope_for(envelope, sizeof(envelope), "acl-cmd-b",
			     "corr-acl-b", "{\"ms\":250}");
	TEST_ASSERT_TRUE(observer_publish(
		CHILD_COMMAND_TOPIC(CHILD_B_ID, "out1.pulse"), envelope));
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		wait_message(CHILD_COMMAND_RESULT_TOPIC(CHILD_B_ID,
							"out1.pulse"),
			     s_case_base),
		"node_b answered the command");

	(void)close(go_fd);
}

/* ------------------------------------------------------------------------- */
/* Skip when no broker is available                                           */
/* ------------------------------------------------------------------------- */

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
	if (host_len >= sizeof(host_buf) || port <= 0) {
		return false;
	}
	memcpy(host_buf, host, host_len);
	host_buf[host_len] = '\0';

	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}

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
	/* The device role of a case: a fresh process that runs the bridge with
	 * the device id the parent picked for it. */
	if (argc == 4 && strcmp(argv[1], CLIENT_ARG) == 0) {
		return device_client_main(argv[2], argv[3]);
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
			"scripts/validate_broker_integration_tests.sh) - the "
			"Node-RED bridge test cannot run without one\n",
			broker_url());
		return EXIT_SKIP;
	}

	UNITY_BEGIN();
	if (argc == 2 && strcmp(argv[1], "--acl") == 0) {
		s_acl_case = true;
		RUN_TEST(test_child_commands_arrive_under_a_prefix_acl);
		return UNITY_END();
	}
	RUN_TEST(test_connect_publishes_meta_availability_and_state);
	RUN_TEST(test_the_documents_are_retained_for_a_new_subscriber);
	RUN_TEST(test_unclean_loss_reports_offline_through_the_will);
	RUN_TEST(test_clean_shutdown_publishes_offline_itself);
	RUN_TEST(test_children_commands_and_removal);
	RUN_TEST(test_children_are_reannounced_after_a_reconnect);
	return UNITY_END();
}
