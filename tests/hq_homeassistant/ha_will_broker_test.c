/*
 * Home Assistant availability last will (LWT) against a real MQTT broker.
 *
 * POSIX only.  The hq_homeassistant integration reports the availability of a
 * device at both ends of a session: `online` on every (re)connect, `offline`
 * from the broker last will the integration registers before the session
 * starts when the session ends *uncleanly*, and `offline` published by
 * hq_integration_deinit() itself when it ends cleanly (the MQTT DISCONNECT
 * suppresses the will).
 *
 * This suite proves both halves end-to-end against the plaintext Mosquitto the
 * broker harness starts on 127.0.0.1:1888 (see
 * scripts/validate_broker_integration_tests.sh):
 *
 *   1. unclean termination: hq_integration_init() registers the availability
 *      will; the client process is killed without an MQTT DISCONNECT (what a
 *      power cut, a panic or an RF loss looks like on the wire) and the broker
 *      publishes `offline` on the availability topic.  A second subscription
 *      receives the message again as a *retained* delivery, which proves the
 *      will was registered with retain=true and that the will topic/payload
 *      equal what the discovery documents advertise;
 *   2. clean termination: hq_integration_deinit() publishes `offline` itself
 *      and then disconnects; the observer receives exactly that one `offline`
 *      and the broker must never publish a will on top of it.
 *
 * The client under test always runs in a child process: "unclean" has to be
 * real (a process cannot lose its own session without a DISCONNECT while
 * keeping an observer of its own alive to receive the will), and it also keeps
 * one Mongoose stack per process.
 *
 * With no broker at HQ_HA_WILL_BROKER_URL (default 127.0.0.1:1888) the suite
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

#include "mongoose.h"
#include "mongoose_process.h"
#include "hq_integration.h"
#include "smart_home_entities.h"
#include "osal_task.h"
#include "unity.h"

#ifdef ESP_PLATFORM
#error "ha_will_broker_test.c targets POSIX only"
#endif

/* The harness starts a dedicated plaintext broker for this suite (see
 * scripts/validate_broker_integration_tests.sh).  Plain MQTT keeps the suite
 * independent of the generated certificate set: the availability will, not the
 * PKI, is what it verifies (the mTLS suite owns that case).  Both values can be
 * overridden to point the suite at another broker. */
#define BROKER_HOST "127.0.0.1"
#define BROKER_PORT 1888
#define BROKER_URL_ENV "HQ_HA_WILL_BROKER_URL"
#define BROKER_URL_DEFAULT "mqtt://127.0.0.1:1888"
/** Exit code that tells the harness "no broker, nothing was verified". */
#define EXIT_SKIP 77

static const char *broker_url(void)
{
	const char *url = getenv(BROKER_URL_ENV);

	return (url != NULL && url[0] != '\0') ? url : BROKER_URL_DEFAULT;
}

/* Identity of the device under test.  The site namespace is left at the
 * integration default ("default"), so the availability topic is exactly the one
 * the discovery documents advertise. */
#define DEVICE_ID "halamp01"
#define AVAILABILITY_TOPIC "hq/v1/default/" DEVICE_ID "/availability"
#define PAYLOAD_ONLINE "online"
#define PAYLOAD_OFFLINE "offline"
#define OBSERVER_CLIENT_ID "hq-ha-will-observer"

#define TEST_WAIT_STEP_MS 25U
#define TEST_WAIT_TOTAL_MS 15000U
/** Window in which a clean shutdown must stay silent besides its own
 * `offline`: a will published on top of it would show up as a third message. */
#define CLEAN_QUIET_WINDOW_MS 3000U

/* ------------------------------------------------------------------------- */
/* Observer (parent process): its own mg_mgr + poll thread                    */
/* ------------------------------------------------------------------------- */

/* The observer owns a Mongoose manager and is the ONLY thread that touches it:
 * mg_mgr is not thread-safe, so the test thread only publishes requests through
 * the plain flags below and waits for the poll thread to service them. */
static struct mg_mgr s_obs_mgr;
static struct mg_connection *s_obs_nc;
static struct mg_connection *s_obs_listener;
static pthread_t s_obs_thread;
static bool s_obs_stop;
static bool s_obs_ready;

static volatile bool s_obs_connected;
static volatile bool s_obs_subscribed;
static volatile int s_msg_count;
static char s_msg_topic[256];
static char s_msg_payload[256];
static bool s_msg_retain;

static volatile unsigned s_obs_connect_requests;
static volatile unsigned s_obs_connect_done;
static char s_obs_pending_topic[256];
static char s_obs_topic[256];

static void observer_ev_handler(struct mg_connection *nc, int ev,
				void *ev_data);

static void observer_request_connect(const char *topic)
{
	struct mg_mqtt_opts opts;

	/* Drop a previous connection so a re-subscription is a genuinely new
	 * SUBSCRIBE: only those receive an already retained message. */
	if (s_obs_nc != NULL) {
		(void)mg_mqtt_disconnect(s_obs_nc, NULL);
		s_obs_nc->is_draining = 1;
	}
	s_obs_nc = NULL;
	s_obs_connected = false;
	s_obs_subscribed = false;

	memset(&opts, 0, sizeof(opts));
	opts.client_id = mg_str(OBSERVER_CLIENT_ID);
	opts.clean = true;
	opts.keepalive = 30;
	opts.version = 4;

	s_obs_nc = mg_mqtt_connect(&s_obs_mgr, broker_url(), &opts,
				   observer_ev_handler, NULL);
	if (s_obs_nc == NULL)
		return;

	snprintf(s_obs_topic, sizeof(s_obs_topic), "%s", topic);
}

static void observer_ev_handler(struct mg_connection *nc, int ev, void *ev_data)
{
	switch (ev) {
	case MG_EV_CONNECT:
		/* Only an mqtts:// broker needs TLS here.  A harness certificate
		 * would be self-signed and the will - not the PKI - is what this
		 * suite verifies (the mTLS suite owns that case), so verification is
		 * skipped. */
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
		size_t topic_len = mm->topic.len < sizeof(s_msg_topic) - 1 ?
					   mm->topic.len :
					   sizeof(s_msg_topic) - 1;
		size_t payload_len = mm->data.len < sizeof(s_msg_payload) - 1 ?
					     mm->data.len :
					     sizeof(s_msg_payload) - 1;

		memcpy(s_msg_topic, mm->topic.buf, topic_len);
		s_msg_topic[topic_len] = '\0';
		memcpy(s_msg_payload, mm->data.buf, payload_len);
		s_msg_payload[payload_len] = '\0';
		/* A replayed retained message carries the retain bit of the fixed
		 * header; a live delivery has it cleared. */
		s_msg_retain = (((uint8_t)mm->dgram.buf[0]) & 0x01) != 0;
		s_msg_count++;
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

	/* A listener is used as the thread's own control connection so the test
	 * thread can wake the poll thread up through mg_wakeup(). */
	s_obs_listener = mg_listen(&s_obs_mgr, "udp://127.0.0.1:0", NULL, NULL);
	s_obs_ready = true;
	if (s_obs_listener == NULL)
		return NULL;

	while (!s_obs_stop) {
		if (s_obs_connect_done != s_obs_connect_requests) {
			observer_request_connect(s_obs_pending_topic);
			s_obs_connect_done = s_obs_connect_requests;
		}
		/* A live CONNACK is the only moment the manager allows a SUBSCRIBE
		 * to be queued for this connection. */
		if (s_obs_connected && !s_obs_subscribed) {
			struct mg_mqtt_opts opts;

			memset(&opts, 0, sizeof(opts));
			opts.topic = mg_str(s_obs_topic);
			opts.qos = 1;
			(void)mg_mqtt_sub(s_obs_nc, &opts);
			s_obs_subscribed = true;
		}
		mg_mgr_poll(&s_obs_mgr, 20);
	}

	mg_mgr_free(&s_obs_mgr);
	return NULL;
}

/* Asks the observer's poll thread for a connection subscribed to `topic` and
 * waits (test thread) until the subscription is live. */
static bool observer_wait_subscribed(const char *topic)
{
	uint32_t waited = 0;

	snprintf(s_obs_pending_topic, sizeof(s_obs_pending_topic), "%s", topic);
	s_obs_connect_requests++;
	if (s_obs_listener != NULL)
		mg_wakeup(&s_obs_mgr, s_obs_listener->id, NULL, 0);

	while (waited < TEST_WAIT_TOTAL_MS &&
	       (s_obs_connect_done != s_obs_connect_requests ||
		!s_obs_subscribed)) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	return s_obs_connect_done == s_obs_connect_requests && s_obs_subscribed;
}

static void observer_reset(void)
{
	s_msg_count = 0;
	s_msg_retain = false;
	memset(s_msg_topic, 0, sizeof(s_msg_topic));
	memset(s_msg_payload, 0, sizeof(s_msg_payload));
}

static bool observer_start(const char *topic)
{
	s_obs_stop = false;
	s_obs_ready = false;
	s_obs_connect_requests = 0;
	s_obs_connect_done = 0;
	s_obs_connected = false;
	s_obs_subscribed = false;
	observer_reset();

	if (pthread_create(&s_obs_thread, NULL, observer_thread_fn, NULL) != 0)
		return false;
	while (!s_obs_ready)
		(void)osal_task_delay_ms(1);

	return observer_wait_subscribed(topic);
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

/* Subscribes again through a brand new connection, which is what a retained
 * message is replayed to. */
static bool observer_resubscribe(const char *topic)
{
	observer_reset();
	return observer_wait_subscribed(topic);
}

/* Deletes a retained message through the observer's connection (poll thread):
 * an empty retained payload is the MQTT way to remove one. */
static void observer_clear_retained(const char *topic)
{
	struct mg_mqtt_opts opts;

	if (s_obs_nc == NULL)
		return;

	memset(&opts, 0, sizeof(opts));
	opts.topic = mg_str(topic);
	opts.message = mg_str("");
	opts.retain = true;
	opts.qos = 0;
	opts.version = 4;
	(void)mg_mqtt_pub(s_obs_nc, &opts);
	(void)osal_task_delay_ms(100U);
}

/* Waits until the observer received (at least) `expected` messages. */
static bool observer_wait_messages(int expected)
{
	uint32_t waited = 0;

	while (waited < TEST_WAIT_TOTAL_MS && s_msg_count < expected) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	return s_msg_count >= expected;
}

/* ------------------------------------------------------------------------- */
/* Client under test (child process)                                          */
/* ------------------------------------------------------------------------- */

typedef enum {
	CLIENT_EXIT_CLEAN = 0, /* hq_integration_deinit(): MQTT DISCONNECT */
	CLIENT_EXIT_UNCLEAN /* the parent kills it: no DISCONNECT at all */
} client_exit_mode_t;

/* Descriptors the parent and the client child use to hand shake.  They are
 * inherited across execve(), which is why the child is a fresh process rather
 * than a fork of this one: the test thread keeps a live Mongoose session open in
 * its own observer. */
#define CLIENT_READY_FD 3
#define CLIENT_GO_FD 4
#define CLIENT_ARG "will-client"

/* Absolute path of this binary, used to spawn the client role (the harness runs
 * the suite from the repository root, and execv() must not depend on the
 * inherited working directory). */
static char s_self_path[PATH_MAX];

/* Child role: run the hq_homeassistant session against the broker, report
 * readiness, then end the session as requested.  Uses return codes, not
 * assertions: it is a separate process the parent asserts on. */
static int will_client_main(const char *mode)
{
	static const hq_integration_config_t config = {
		.endpoint = NULL, /* filled below from the environment */
		.integration_id = DEVICE_ID,
		.credential = "",
		.device_name = "Lamp",
		.entities = smart_home_entities,
	.entity_count = SMART_HOME_ENTITY_COUNT,
	};
	hq_integration_config_t cfg = config;
	hq_integration_status_t status;
	char byte = 0;
	uint32_t waited = 0;
	bool ready = false;

	cfg.endpoint = broker_url();

	MongooseProcess_Init();
	ready = hq_integration_init(&cfg) == HQ_INTEGRATION_OK;

	/* READY means the session is up, the discovery documents are published and
	 * `online` is queued, so the observer sees a live device before the session
	 * ends. */
	while (ready && waited < TEST_WAIT_TOTAL_MS) {
		if (hq_integration_status(&status) == HQ_INTEGRATION_OK &&
		    status.connection == HQ_INTEGRATION_CONNECTION_READY) {
			break;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	ready = ready && status.connection == HQ_INTEGRATION_CONNECTION_READY;

	(void)write(CLIENT_READY_FD, ready ? "1" : "0", 1);
	(void)close(CLIENT_READY_FD);

	/* Wait for the parent's go-ahead so its subscription is in place and the
	 * `online` message has been delivered before the session ends. */
	(void)read(CLIENT_GO_FD, &byte, 1);
	(void)close(CLIENT_GO_FD);

	if (!ready)
		return 2;

	if (strcmp(mode, "clean") == 0) {
		/* Reports `offline` itself, then sends the DISCONNECT that keeps the
		 * broker from publishing the will. */
		hq_integration_deinit();
		MongooseProcess_Deinit();
		return 0;
	}

	/* Unclean termination: no MQTT DISCONNECT, no transport shutdown and no
	 * deinitialization.  The parent sends SIGKILL, so the session disappears
	 * exactly like a power cut; the broker answers with the last will. */
	for (;;)
		(void)osal_task_delay_ms(100U);

	return 3;
}

/* Spawns the client role as a fresh process and waits until it is connected and
 * READY.  The go-ahead descriptor is handed back so the caller releases the
 * client only once its observer is subscribed and `online` was received. */
static pid_t will_client_spawn(client_exit_mode_t mode, int *go_fd_out)
{
	int ready_pipe[2];
	int go_pipe[2];
	pid_t child;
	char status = '0';
	ssize_t n;
	const char *mode_arg = mode == CLIENT_EXIT_CLEAN ? "clean" : "unclean";

	if (pipe(ready_pipe) != 0)
		return -1;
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
		/* Fresh image: the parent's observer thread and transport session never
		 * leak into the client process. */
		char *const argv[] = { s_self_path, (char *)CLIENT_ARG,
				       (char *)mode_arg, NULL };

		(void)close(ready_pipe[0]);
		(void)close(go_pipe[1]);
		/* dup2() is a no-op when the descriptor already has the target number,
		 * so an original is only closed when it really is a second copy of the
		 * same open file. */
		if (ready_pipe[1] != CLIENT_READY_FD) {
			if (dup2(ready_pipe[1], CLIENT_READY_FD) < 0)
				_exit(127);
			(void)close(ready_pipe[1]);
		}
		if (go_pipe[0] != CLIENT_GO_FD) {
			if (dup2(go_pipe[0], CLIENT_GO_FD) < 0)
				_exit(127);
			(void)close(go_pipe[0]);
		}
		execv(s_self_path, argv);
		_exit(127);
	}

	(void)close(ready_pipe[1]);
	(void)close(go_pipe[0]);

	n = read(ready_pipe[0], &status, 1);
	(void)close(ready_pipe[0]);
	if (n != 1 || status != '1') {
		(void)close(go_pipe[1]);
		(void)kill(child, SIGKILL);
		(void)waitpid(child, NULL, 0);
		return -1;
	}

	*go_fd_out = go_pipe[1];
	return child;
}

static void will_client_go(int go_fd)
{
	(void)write(go_fd, "g", 1);
	(void)close(go_fd);
}

/* ------------------------------------------------------------------------- */
/* Fixture                                                                    */
/* ------------------------------------------------------------------------- */

/* A broker keeps retained messages across runs, so every case starts from a
 * clean availability topic: subscribe to it and delete whatever a previous
 * (possibly crashed) run left behind.  Without this a stale retained will would
 * be delivered to the fresh subscription of the next run. */
static void clear_stale_retained(void)
{
	TEST_ASSERT_TRUE_MESSAGE(
		observer_start(AVAILABILITY_TOPIC),
		"observer subscribed to the availability topic for the retained cleanup");
	observer_clear_retained(AVAILABILITY_TOPIC);
	observer_stop();
}

void setUp(void)
{
	observer_reset();
	clear_stale_retained();
}

void tearDown(void)
{
	observer_stop();
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                      */
/* ------------------------------------------------------------------------- */

static void test_unclean_loss_reports_offline_through_the_will(void)
{
	int go_fd = -1;
	int wstatus = 0;
	pid_t child;

	TEST_ASSERT_TRUE_MESSAGE(
		observer_start(AVAILABILITY_TOPIC),
		"observer subscribed to the availability topic");

	child = will_client_spawn(CLIENT_EXIT_UNCLEAN, &go_fd);
	TEST_ASSERT_TRUE_MESSAGE(
		child > 0, "client initialized the integration on the broker");

	/* The device is live: its birth message arrived on the availability
	 * topic. */
	TEST_ASSERT_TRUE_MESSAGE(
		observer_wait_messages(1),
		"observer received the availability of the session");
	TEST_ASSERT_EQUAL_STRING(AVAILABILITY_TOPIC, s_msg_topic);
	TEST_ASSERT_EQUAL_STRING(PAYLOAD_ONLINE, s_msg_payload);

	will_client_go(go_fd);

	/* Killing the process closes the TCP session with no MQTT DISCONNECT: the
	 * only thing that can report the device gone is the last will. */
	TEST_ASSERT_EQUAL_INT(0, kill(child, SIGKILL));
	TEST_ASSERT_EQUAL_INT_MESSAGE(child, waitpid(child, &wstatus, 0),
				      "client process reaped");
	TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(wstatus) &&
					 WTERMSIG(wstatus) == SIGKILL,
				 "client died uncleanly (no clean shutdown)");

	TEST_ASSERT_TRUE_MESSAGE(observer_wait_messages(2),
				 "broker published the availability will");
	TEST_ASSERT_EQUAL_INT_MESSAGE(2, s_msg_count,
				      "exactly one will publication");
	/* The will carries the topic and the payload the discovery documents
	 * advertise for the availability of the device. */
	TEST_ASSERT_EQUAL_STRING_MESSAGE(
		AVAILABILITY_TOPIC, s_msg_topic,
		"will topic on the availability topic");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(PAYLOAD_OFFLINE, s_msg_payload,
					 "will payload is `offline`");

	/* The state must survive for the next subscriber only if the will was
	 * registered with retain=true, which an availability topic requires. */
	TEST_ASSERT_TRUE_MESSAGE(
		observer_resubscribe(AVAILABILITY_TOPIC),
		"second observer subscribed to the availability topic");
	TEST_ASSERT_TRUE_MESSAGE(observer_wait_messages(1),
				 "retained availability will replayed");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(PAYLOAD_OFFLINE, s_msg_payload,
					 "retained will payload replayed");
	TEST_ASSERT_TRUE_MESSAGE(s_msg_retain,
				 "will was registered with retain=true");

	observer_clear_retained(AVAILABILITY_TOPIC);
}

static void test_clean_shutdown_publishes_offline_itself(void)
{
	int go_fd = -1;
	int wstatus = 0;
	pid_t child;

	TEST_ASSERT_TRUE_MESSAGE(
		observer_start(AVAILABILITY_TOPIC),
		"observer subscribed to the availability topic");

	child = will_client_spawn(CLIENT_EXIT_CLEAN, &go_fd);
	TEST_ASSERT_TRUE_MESSAGE(
		child > 0, "client initialized the integration on the broker");

	TEST_ASSERT_TRUE_MESSAGE(
		observer_wait_messages(1),
		"observer received the availability of the session");
	TEST_ASSERT_EQUAL_STRING(PAYLOAD_ONLINE, s_msg_payload);

	will_client_go(go_fd);

	TEST_ASSERT_EQUAL_INT_MESSAGE(child, waitpid(child, &wstatus, 0),
				      "client process reaped");
	TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(wstatus) &&
					 WEXITSTATUS(wstatus) == 0,
				 "client shut down cleanly");

	/* hq_integration_deinit() publishes `offline` itself, because the MQTT
	 * DISCONNECT it sends suppresses the will. */
	TEST_ASSERT_TRUE_MESSAGE(observer_wait_messages(2),
				 "clean shutdown published `offline` itself");
	TEST_ASSERT_EQUAL_STRING(AVAILABILITY_TOPIC, s_msg_topic);
	TEST_ASSERT_EQUAL_STRING(PAYLOAD_OFFLINE, s_msg_payload);

	/* The broker must not publish the will on top of that: give it the same
	 * window it has in the unclean case to publish anything. */
	(void)osal_task_delay_ms(CLEAN_QUIET_WINDOW_MS);
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		2, s_msg_count,
		"a clean shutdown must not make the broker publish the will");
}

static void ha_will_broker_tests_run(void)
{
	/* The clean case runs second and leaves no retained message behind, so the
	 * cases cannot influence each other. */
	RUN_TEST(test_unclean_loss_reports_offline_through_the_will);
	RUN_TEST(test_clean_shutdown_publishes_offline_itself);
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
	int rc;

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

	rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	(void)close(fd);
	return rc == 0;
}

int main(int argc, char *argv[])
{
	/* The client role of a case: a fresh process that runs the Home Assistant
	 * session and then either disconnects cleanly or waits to be killed.
	 * Dispatched before anything else so the child never starts the observer. */
	if (argc == 3 && strcmp(argv[1], CLIENT_ARG) == 0)
		return will_client_main(argv[2]);

	if (realpath(argv[0], s_self_path) == NULL) {
		fprintf(stderr,
			"cannot resolve the test binary path '%s': %s\n",
			argv[0], strerror(errno));
		return EXIT_FAILURE;
	}

	if (!broker_is_reachable()) {
		fprintf(stderr,
			"SKIP: no MQTT broker on " BROKER_HOST
			":%d - start the "
			"harness broker (scripts/validate_broker_integration_"
			"tests.sh) to run the availability will test\n",
			BROKER_PORT);
		return EXIT_SKIP;
	}

	UNITY_BEGIN();
	ha_will_broker_tests_run();
	return UNITY_END();
}
