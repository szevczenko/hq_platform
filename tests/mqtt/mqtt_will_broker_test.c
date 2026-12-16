/*
 * Broker last will (LWT) integration test against a real MQTT broker.
 *
 * POSIX-only.  Unlike mqtt_safety_gate_test.c (which uses an in-process
 * broker double and decodes the CONNECT packet itself), this suite proves the
 * end-to-end broker behaviour of the will against the plaintext Mosquitto the
 * broker harness starts on 127.0.0.1:1887 (see
 * scripts/validate_broker_integration_tests.sh):
 *
 *   1. clean termination: mqtt_app_deinit() sends an MQTT DISCONNECT, so the
 *      broker must NOT publish the will - an observer subscribed to the will
 *      topic receives nothing;
 *   2. unclean termination: the client process dies without a DISCONNECT
 *      (what a power cut, a panic or an RF loss looks like on the wire), and
 *      the broker publishes the will to the observer.  A second subscription
 *      then receives the message again as a *retained* delivery, which proves
 *      the will was registered with retain=true.
 *
 * The two cases use distinct will topics, so the retained message of the
 * unclean case can never be mistaken for a will of the clean case, and the
 * retained message is removed again at the end so repeated runs stay clean.
 *
 * The client under test always runs in a child process: "unclean" must be
 * real (a process cannot close its own TCP session without a DISCONNECT while
 * keeping an observer of its own alive to receive the will), and it also keeps
 * one Mongoose/TLS stack per process.
 *
 * With no broker at HQ_WILL_BROKER_URL (default 127.0.0.1:1887) the suite
 * prints the reason and exits with code 77 (skip), so the harness reports
 * NOT RUN instead of passing silently.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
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
#include "mqtt_app.h"
#include "mqtt_config.h"
#include "osal_task.h"
#include "unity.h"

#ifdef ESP_PLATFORM
#error "mqtt_will_broker_test.c targets POSIX only"
#endif

/* The harness starts a dedicated plaintext broker for this suite (see
 * scripts/validate_broker_integration_tests.sh).  Plain MQTT keeps the suite
 * independent of the generated certificate set: the will, not the PKI, is what
 * this test verifies (the mTLS suite owns that case).  Both values can be
 * overridden to point the suite at another broker. */
#define BROKER_HOST "127.0.0.1"
#define BROKER_PORT 1887
#define BROKER_URL_ENV "HQ_WILL_BROKER_URL"
#define BROKER_URL_DEFAULT "mqtt://127.0.0.1:1887"
/** Exit code that tells the harness "no broker, nothing was verified". */
#define EXIT_SKIP 77

static const char *broker_url(void)
{
	const char *url = getenv(BROKER_URL_ENV);

	return (url != NULL && url[0] != '\0') ? url : BROKER_URL_DEFAULT;
}

#define WILL_TOPIC_CLEAN "hq/test/will/clean"
#define WILL_TOPIC_UNCLEAN "hq/test/will/unclean"
#define WILL_PAYLOAD "offline"
#define OBSERVER_CLIENT_ID "hq-will-observer"

#define TEST_WAIT_STEP_MS 25U
#define TEST_WAIT_TOTAL_MS 15000U
/** Window during which a clean shutdown must stay silent on the will topic. */
#define CLEAN_QUIET_WINDOW_MS 3000U

/* ------------------------------------------------------------------------- */
/* Observer (parent process): its own mg_mgr + poll thread                    */
/* ------------------------------------------------------------------------- */

static struct mg_mgr s_obs_mgr;
static struct mg_connection *s_obs_nc;
static struct mg_connection *s_obs_listener;
static pthread_t s_obs_thread;
static bool s_obs_stop;
static bool s_obs_ready;

static volatile bool s_obs_connected;
static volatile bool s_obs_subscribed;
static volatile int s_will_count;
static char s_will_topic[256];
static char s_will_payload[256];
static int s_will_qos = -1;
static bool s_will_retain;

static void observer_request_connect(const char *will_topic);
static void observer_disconnect(void);
static bool observer_publish_clear(const char *topic);
static void observer_reset_will_state(void);

static void observer_ev_handler(struct mg_connection *nc, int ev, void *ev_data)
{
	switch (ev) {
	case MG_EV_CONNECT: {
		struct mg_tls_opts tls;

		/* Only an mqtts:// broker needs TLS here.  A harness certificate
		 * would be self-signed and the will - not the PKI - is what this
		 * suite verifies (the mTLS suite owns that case), so verification is
		 * skipped. */
		if (!mg_url_is_ssl(broker_url()))
			break;
		memset(&tls, 0, sizeof(tls));
		tls.skip_verification = 1;
		mg_tls_init(nc, &tls);
		break;
	}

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
		size_t topic_len = mm->topic.len < sizeof(s_will_topic) - 1 ?
					   mm->topic.len :
					   sizeof(s_will_topic) - 1;
		size_t payload_len = mm->data.len < sizeof(s_will_payload) - 1 ?
					     mm->data.len :
					     sizeof(s_will_payload) - 1;

		memcpy(s_will_topic, mm->topic.buf, topic_len);
		s_will_topic[topic_len] = '\0';
		memcpy(s_will_payload, mm->data.buf, payload_len);
		s_will_payload[payload_len] = '\0';
		s_will_qos = (int)mm->qos;
		/* A replayed retained message carries the retain bit of the fixed
		 * header; a live delivery has it cleared. */
		s_will_retain = (((uint8_t)mm->dgram.buf[0]) & 0x01) != 0;
		s_will_count++;
		break;
	}

	default:
		break;
	}
}

/* The observer owns a Mongoose manager and is the ONLY thread that touches it:
 * mg_mgr is not thread-safe, so the test thread only publishes requests
 * through the plain flags below and waits for the poll thread to service them.
 * (Mixing mg_mqtt_connect()/mg_mqtt_pub() from the test thread with
 * mg_mgr_poll() on the poll thread corrupts the manager, which shows up as a
 * crash deep inside the TLS stack.) */
static volatile unsigned s_obs_connect_requests; /* connect requests */
static volatile unsigned s_obs_connect_done; /* serviced requests */
static char s_obs_pending_topic[256]; /* topic for the next request */
static char s_obs_topic[256]; /* topic of the live subscription */
static volatile bool s_obs_clear_requested;
static volatile bool s_obs_clear_done;
static char s_obs_clear_topic[256];

static void *observer_thread_fn(void *arg)
{
	uint32_t waited = 0;

	(void)arg;
	memset(&s_obs_mgr, 0, sizeof(s_obs_mgr));
	mg_mgr_init(&s_obs_mgr);

	/* A listener is used as the thread's own control connection so the test
	 * thread can wake the poll thread up through mg_wakeup(). */
	s_obs_listener = mg_listen(&s_obs_mgr, "udp://127.0.0.1:0", NULL, NULL);
	if (s_obs_listener == NULL) {
		s_obs_ready = true;
		return NULL;
	}
	s_obs_ready = true;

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
			mg_mqtt_sub(s_obs_nc, &opts);
			s_obs_subscribed = true;
		}
		if (s_obs_clear_requested && s_obs_nc != NULL) {
			(void)observer_publish_clear(s_obs_clear_topic);
			s_obs_clear_requested = false;
			s_obs_clear_done = true;
		}
		mg_mgr_poll(&s_obs_mgr, 20);
		if (waited < 10U)
			waited++;
	}

	mg_mgr_free(&s_obs_mgr);
	return NULL;
}

/* Asks the observer's poll thread for a connection subscribed to `will_topic`
 * and waits (test thread) until the subscription is live. */
static bool observer_wait_subscribed(const char *will_topic)
{
	uint32_t waited = 0;

	snprintf(s_obs_pending_topic, sizeof(s_obs_pending_topic), "%s",
		 will_topic);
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

static bool observer_start(const char *will_topic)
{
	s_obs_stop = false;
	s_obs_ready = false;
	s_obs_connect_requests = 0;
	s_obs_connect_done = 0;
	s_obs_clear_requested = false;
	s_obs_clear_done = false;
	observer_reset_will_state();

	if (pthread_create(&s_obs_thread, NULL, observer_thread_fn, NULL) != 0)
		return false;
	while (!s_obs_ready)
		(void)osal_task_delay_ms(1);

	return observer_wait_subscribed(will_topic);
}

static void observer_stop(void)
{
	s_obs_stop = true;
	(void)pthread_join(s_obs_thread, NULL);
	s_obs_listener = NULL;
	s_obs_nc = NULL;
}

/* Subscribes again through a brand new connection (poll thread), which is what
 * a retained message is replayed to. */
static bool observer_resubscribe(const char *will_topic)
{
	observer_reset_will_state();
	return observer_wait_subscribed(will_topic);
}

/* Deletes a retained message through the observer's connection (poll thread). */
static void observer_clear_retained(const char *topic)
{
	uint32_t waited = 0;

	snprintf(s_obs_clear_topic, sizeof(s_obs_clear_topic), "%s", topic);
	s_obs_clear_done = false;
	s_obs_clear_requested = true;
	if (s_obs_listener != NULL)
		mg_wakeup(&s_obs_mgr, s_obs_listener->id, NULL, 0);

	while (waited < 2000U && !s_obs_clear_done) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	(void)osal_task_delay_ms(100U);
}

/* Starts a new observer connection (a previous one is dropped first, so a
 * re-subscription is a genuinely new SUBSCRIBE - only those receive an already
 * retained message).
 *
 * Runs on the observer's poll thread and therefore NEVER waits for the
 * handshake: it only queues the CONNECT here.  The SUBSCRIBE follows from
 * observer_thread_fn() once the CONNACK arrives, and the test thread waits for
 * the resulting flags. */
static void observer_request_connect(const char *will_topic)
{
	struct mg_mqtt_opts opts;

	observer_disconnect();

	memset(&opts, 0, sizeof(opts));
	opts.client_id = mg_str(OBSERVER_CLIENT_ID);
	opts.clean = true;
	opts.keepalive = 30;
	opts.version = 4;

	s_obs_connected = false;
	s_obs_subscribed = false;

	s_obs_nc = mg_mqtt_connect(&s_obs_mgr, broker_url(), &opts,
				   observer_ev_handler, NULL);
	if (s_obs_nc == NULL)
		return;

	snprintf(s_obs_topic, sizeof(s_obs_topic), "%s", will_topic);
}

/* Drops the observer connection so the next subscription is a *new* one: only
 * a new subscription receives an existing retained message.  Runs on the
 * observer's poll thread. */
static void observer_disconnect(void)
{
	if (s_obs_nc != NULL) {
		mg_mqtt_disconnect(s_obs_nc, NULL);
		s_obs_nc->is_draining = 1;
	}
	s_obs_nc = NULL;
	s_obs_connected = false;
	s_obs_subscribed = false;
}

static void observer_reset_will_state(void)
{
	s_will_count = 0;
	s_will_qos = -1;
	s_will_retain = false;
	memset(s_will_topic, 0, sizeof(s_will_topic));
	memset(s_will_payload, 0, sizeof(s_will_payload));
}

/* Publishes an empty retained message: the MQTT way to delete a retained one.
 * Runs on the observer's poll thread. */
static bool observer_publish_clear(const char *topic)
{
	struct mg_mqtt_opts opts;

	if (s_obs_nc == NULL)
		return false;

	memset(&opts, 0, sizeof(opts));
	opts.topic = mg_str(topic);
	opts.message = mg_str("");
	opts.retain = true;
	opts.qos = 0;
	opts.version = 4;
	(void)mg_mqtt_pub(s_obs_nc, &opts);
	return true;
}

/* ------------------------------------------------------------------------- */
/* Client under test (child process)                                          */
/* ------------------------------------------------------------------------- */

/* How the client child ends the session. */
typedef enum {
	CLIENT_EXIT_CLEAN = 0, /* mqtt_app_deinit(): sends an MQTT DISCONNECT */
	CLIENT_EXIT_UNCLEAN /* _exit(): the socket closes with no DISCONNECT */
} client_exit_mode_t;

/* Descriptors the parent and the client child use to hand shake.  They are
 * inherited across execve(), which is why the child is a fresh process rather
 * than a fork of this one: the test thread keeps a live Mongoose/TLS session
 * open in its own observer, and forking a process with threads mid-TLS leaves
 * the child with inconsistent library state. */
#define WILL_CLIENT_READY_FD 3
#define WILL_CLIENT_GO_FD 4
#define WILL_CLIENT_ARG "will-client"

/* Absolute path of this binary, used to spawn the client role (the harness
 * runs the suite from the repository root, and execv() must not depend on the
 * inherited working directory). */
static char s_self_path[4096];

/* Child role: connect with the will, report readiness, then end the session as
 * requested.  Uses return codes, not assertions: it is a separate process the
 * parent asserts on, and the unclean case has to disappear mid-lifecycle. */
static int will_client_main(const char *mode)
{
	char byte = 0;
	mqtt_will_t will;
	uint32_t waited = 0;
	bool ok;
	int ready_fd = WILL_CLIENT_READY_FD;
	int go_fd = WILL_CLIENT_GO_FD;

	memset(&will, 0, sizeof(will));
	will.topic = strcmp(mode, "clean") == 0 ? WILL_TOPIC_CLEAN :
						  WILL_TOPIC_UNCLEAN;
	will.payload = WILL_PAYLOAD;
	will.qos = 1;
	will.retain = true;

	MongooseProcess_Init();
	mqtt_config_init();
	ok = mqtt_config_set_string(broker_url(),
				    MQTT_CONFIG_VALUE_ADDRESS) &&
	     mqtt_config_set_string("hq-will-client",
				    MQTT_CONFIG_VALUE_CLIENT_ID) &&
	     mqtt_config_set_bool(mg_url_is_ssl(broker_url()),
				  MQTT_CONFIG_VALUE_SSL) &&
	     mqtt_app_set_will(&will);

	if (ok) {
		mqtt_app_init();
		while (waited < TEST_WAIT_TOTAL_MS) {
			if (mqtt_app_is_connected())
				break;
			(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
			waited += TEST_WAIT_STEP_MS;
		}
		ok = mqtt_app_is_connected();
	}

	(void)write(ready_fd, ok ? "1" : "0", 1);
	(void)close(ready_fd);

	/* Wait for the parent's go-ahead so the observer subscription is in place
	 * before the session ends. */
	(void)read(go_fd, &byte, 1);
	(void)close(go_fd);

	if (!ok)
		return 2;

	if (strcmp(mode, "clean") == 0) {
		mqtt_app_deinit();
		MongooseProcess_Deinit();
		return 0;
	}

	/* Unclean termination: no MQTT DISCONNECT, no transport shutdown and no
	 * deinitialization - the process simply disappears, exactly like a power
	 * cut or a panic.  The broker answers with the last will. */
	_exit(0);
}

/* Spawns the client role of `will_topic` as a fresh process, waits until it is
 * connected with the will registered and returns its pid.  The go-ahead
 * descriptor is handed back so the caller releases the client only once its
 * observer is subscribed. */
static pid_t will_client_spawn(const char *will_topic, client_exit_mode_t mode,
			       int *go_fd_out)
{
	int ready_pipe[2];
	int go_pipe[2];
	pid_t child;
	char status = '0';
	ssize_t n;
	const char *mode_arg = mode == CLIENT_EXIT_CLEAN ? "clean" : "unclean";

	/* The will topic is implied by the mode; the argument only keeps the two
	 * roles distinguishable in a process listing. */
	(void)will_topic;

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
		/* Fresh image: the parent's observer thread and TLS session never
		 * leak into the client process. */
		char *const argv[] = { s_self_path, (char *)WILL_CLIENT_ARG,
				       (char *)mode_arg, NULL };

		(void)close(ready_pipe[0]);
		(void)close(go_pipe[1]);
		/* dup2() is a no-op when the descriptor already has the target
		 * number, so an original is only closed when it really is a second
		 * copy of the same open file. */
		if (ready_pipe[1] != WILL_CLIENT_READY_FD) {
			if (dup2(ready_pipe[1], WILL_CLIENT_READY_FD) < 0)
				_exit(127);
			(void)close(ready_pipe[1]);
		}
		if (go_pipe[0] != WILL_CLIENT_GO_FD) {
			if (dup2(go_pipe[0], WILL_CLIENT_GO_FD) < 0)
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
 * clean will topic: subscribe to it and delete whatever a previous (possibly
 * crashed) run left behind.  Without this a stale retained will would make the
 * clean-termination case fail on the next run. */
static void clear_stale_retained(const char *will_topic)
{
	TEST_ASSERT_TRUE_MESSAGE(
		observer_start(will_topic),
		"observer subscribed to the will topic for the retained cleanup");
	observer_clear_retained(will_topic);
	observer_stop();
}

void setUp(void)
{
	observer_reset_will_state();
	s_obs_connected = false;
	s_obs_subscribed = false;

	clear_stale_retained(WILL_TOPIC_CLEAN);
	clear_stale_retained(WILL_TOPIC_UNCLEAN);
}

void tearDown(void)
{
	observer_stop();
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                      */
/* ------------------------------------------------------------------------- */

static void test_clean_disconnect_does_not_publish_the_will(void)
{
	int go_fd = -1;
	int wstatus = 0;
	pid_t child;

	TEST_ASSERT_TRUE_MESSAGE(
		observer_start(WILL_TOPIC_CLEAN),
		"observer subscribed to the will topic");

	child = will_client_spawn(WILL_TOPIC_CLEAN, CLIENT_EXIT_CLEAN, &go_fd);
	TEST_ASSERT_TRUE_MESSAGE(child > 0,
				 "client connected with the will registered");

	/* Release the client: mqtt_app_deinit() sends a real MQTT DISCONNECT, and
	 * the client exits only after the transport closed the session. */
	will_client_go(go_fd);

	TEST_ASSERT_EQUAL_INT_MESSAGE(child, waitpid(child, &wstatus, 0),
				      "client process reaped");
	TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0,
				 "client shut down cleanly");

	/* Give the broker the same window it has in the unclean case to publish
	 * anything; nothing may arrive. */
	(void)osal_task_delay_ms(CLEAN_QUIET_WINDOW_MS);

	TEST_ASSERT_EQUAL_INT_MESSAGE(
		0, s_will_count,
		"a clean mqtt_app_deinit() must not publish the will");
	/* Leave the broker as the test found it. */
	observer_clear_retained(WILL_TOPIC_CLEAN);
}

static void test_unclean_termination_publishes_the_will(void)
{
	int go_fd = -1;
	int wstatus = 0;
	uint32_t waited = 0;
	pid_t child;

	TEST_ASSERT_TRUE_MESSAGE(
		observer_start(WILL_TOPIC_UNCLEAN),
		"observer subscribed to the will topic");

	child = will_client_spawn(WILL_TOPIC_UNCLEAN, CLIENT_EXIT_UNCLEAN, &go_fd);
	TEST_ASSERT_TRUE_MESSAGE(child > 0,
				 "client connected with the will registered");

	/* Release the client: it exits without an MQTT DISCONNECT. */
	will_client_go(go_fd);

	while (waited < TEST_WAIT_TOTAL_MS && s_will_count == 0) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}

	TEST_ASSERT_EQUAL_INT_MESSAGE(1, s_will_count,
				      "broker published exactly one will");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(WILL_TOPIC_UNCLEAN, s_will_topic,
					 "will topic published by the broker");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(WILL_PAYLOAD, s_will_payload,
					 "will payload published by the broker");
	TEST_ASSERT_EQUAL_INT_MESSAGE(1, s_will_qos, "will QoS on the wire");

	TEST_ASSERT_EQUAL_INT_MESSAGE(child, waitpid(child, &wstatus, 0),
				      "client process reaped");
	TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0,
				 "client process ended without a clean shutdown");

	/* The state must hold for the next subscriber only if the will was
	 * registered with retain=true, which the availability topic requires. */
	TEST_ASSERT_TRUE_MESSAGE(observer_resubscribe(WILL_TOPIC_UNCLEAN),
				 "second observer subscribed to the will topic");

	waited = 0;
	while (waited < TEST_WAIT_TOTAL_MS && s_will_count == 0) {
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	TEST_ASSERT_EQUAL_INT_MESSAGE(1, s_will_count,
				      "retained will replayed to a new subscriber");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(WILL_PAYLOAD, s_will_payload,
					 "retained will payload replayed");
	TEST_ASSERT_TRUE_MESSAGE(s_will_retain,
				 "will was registered with retain=true");

	observer_clear_retained(WILL_TOPIC_UNCLEAN);
}

static void mqtt_will_broker_tests_run(void)
{
	/* The clean case runs first and uses its own will topic, so the retained
	 * will of the unclean case can never leak into it. */
	RUN_TEST(test_clean_disconnect_does_not_publish_the_will);
	RUN_TEST(test_unclean_termination_publishes_the_will);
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
	/* The client role of a case: a fresh process that connects with the will
	 * and then either disconnects cleanly or disappears.  Dispatched before
	 * anything else so the child never starts the observer. */
	if (argc == 3 && strcmp(argv[1], WILL_CLIENT_ARG) == 0)
		return will_client_main(argv[2]);

	if (realpath(argv[0], s_self_path) == NULL) {
		fprintf(stderr,
			"cannot resolve the test binary path '%s': %s\n", argv[0],
			strerror(errno));
		return EXIT_FAILURE;
	}

	if (!broker_is_reachable()) {
		fprintf(stderr,
			"SKIP: no MQTT broker on " BROKER_HOST ":%d - start the "
			"harness broker (scripts/validate_broker_integration_"
			"tests.sh) to run the last-will test\n",
			BROKER_PORT);
		return EXIT_SKIP;
	}

	UNITY_BEGIN();
	mqtt_will_broker_tests_run();
	return UNITY_END();
}
