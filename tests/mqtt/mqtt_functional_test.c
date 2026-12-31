#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mqtt_app.h"
#include "mqtt_backend.h"
#include "mqtt_config.h"
#include "mongoose_process.h"
#include "osal_file.h"
#include "osal_mount.h"
#include "osal_task.h"
#include "unity.h"

#ifdef ESP_PLATFORM
#define TEST_IMAGE_PATH "flash_test"
#define TEST_MOUNT_POINT "/littlefs"
#else
#define TEST_IMAGE_PATH "/tmp/mqtt_functional_test.img"
#define TEST_MOUNT_POINT "/"
#endif

#define TEST_TOPIC "hq/test/functional"
#define TEST_RETAIN_TOPIC "hq/test/functional/retained"
#define TEST_NONRETAIN_TOPIC "hq/test/functional/nonretained"
#define TEST_PERSISTENT_BEFORE_TOPIC "hq/test/functional/persistent/before"
#define TEST_PERSISTENT_CALLBACK_TOPIC "hq/test/functional/persistent/callback"
#define TEST_PERSISTENT_RECONNECT_TOPIC "hq/test/functional/persistent/reconnect"
#define TEST_PERSISTENT_MIXED_A_TOPIC "hq/test/functional/persistent/mixed/a"
#define TEST_PERSISTENT_MIXED_B_TOPIC "hq/test/functional/persistent/mixed/b"
#define TEST_PERSISTENT_QOS_TOPIC "hq/test/functional/persistent/qos"
#define TEST_PERSISTENT_GEN_UNSUB_TOPIC \
	"hq/test/functional/persistent/gen/unsub"
#define TEST_PERSISTENT_GEN_SUB_TOPIC "hq/test/functional/persistent/gen/sub"
#define TEST_PERSISTENT_ORDER_TOPIC "hq/test/functional/persistent/order"
#define TEST_TIMEOUT_MS 3000U
#define TEST_WAIT_STEP_MS 50U
#define TEST_WAIT_TOTAL_MS 10000U
#define TEST_SETTLE_MS 400U

static volatile bool g_msg_received = false;
static volatile int g_msg_count = 0;
static char g_last_topic[256] = { 0 };
static char g_last_payload[512] = { 0 };
static volatile bool g_connect_cb_ran = false;
static volatile bool g_connect_cb_subscribed = false;
static volatile int g_connect_count = 0;

static bool setup_fs(void)
{
	(void)osal_unmount(TEST_MOUNT_POINT);
	(void)osal_rmfs(TEST_IMAGE_PATH);

	if (osal_initfs(NULL, TEST_IMAGE_PATH, TEST_MOUNT_POINT, 4096U, 256U) !=
	    OSAL_SUCCESS) {
		return false;
	}
	if (osal_mkfs(NULL, TEST_IMAGE_PATH, TEST_MOUNT_POINT, 4096U, 256U) !=
	    OSAL_SUCCESS) {
		return false;
	}
	if (osal_mount(TEST_IMAGE_PATH, TEST_MOUNT_POINT) != OSAL_SUCCESS) {
		return false;
	}

	return true;
}

static void teardown_fs(void)
{
	(void)osal_unmount(TEST_MOUNT_POINT);
	(void)osal_rmfs(TEST_IMAGE_PATH);
}

static bool osal_write_file(const char *path, const char *data, size_t len)
{
	osal_file_id_t fd;
	int32_t n;

	fd = osal_open_create(
		path, OSAL_FILE_FLAG_CREATE | OSAL_FILE_FLAG_TRUNCATE,
		OSAL_WRITE_ONLY);
	if (fd < 0)
		return false;

	n = osal_write(fd, data, len);
	(void)osal_close(fd);
	return n >= 0 && (size_t)n == len;
}

static bool osal_read_file(const char *path, char *buffer, size_t max_len)
{
	osal_fstat_t st = { 0 };
	osal_file_id_t fd;
	size_t to_read;
	int32_t n;

	if (!path || !buffer || max_len < 2)
		return false;

	if (osal_stat(path, &st) != OSAL_SUCCESS || st.file_size == 0)
		return false;

	fd = osal_open_create(path, OSAL_FILE_FLAG_NONE, OSAL_READ_ONLY);
	if (fd < 0)
		return false;

	to_read = st.file_size < max_len - 1 ? st.file_size : max_len - 1;
	n = osal_read(fd, buffer, to_read);
	(void)osal_close(fd);

	if (n < 0)
		return false;

	buffer[n] = '\0';
	return true;
}

static bool provision_cert_from_host(const char *host_path,
				     const char *osal_path)
{
	FILE *fp;
	char buf[MQTT_CERT_MAX_SIZE];
	size_t n;

	fp = fopen(host_path, "rb");
	if (!fp)
		return false;

	n = fread(buf, 1, sizeof(buf) - 1, fp);
	(void)fclose(fp);
	if (n == 0)
		return false;

	buf[n] = '\0';
	return osal_write_file(osal_path, buf, n);
}

static bool provision_cert_file(const char *name, const char *osal_dest)
{
	char path[256] = { 0 };
	const char *prefixes[] = { "cert/", "../cert/", "../../cert/" };

	for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		(void)snprintf(path, sizeof(path), "%s%s", prefixes[i], name);
		if (provision_cert_from_host(path, osal_dest))
			return true;
	}

	return false;
}

static bool wait_for_connected(bool expected)
{
	uint32_t waited = 0;
	while (waited < TEST_WAIT_TOTAL_MS) {
		if (mqtt_app_is_connected() == expected) {
			return true;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	return false;
}

static bool wait_for_message(void)
{
	uint32_t waited = 0;
	while (waited < TEST_WAIT_TOTAL_MS) {
		if (g_msg_received) {
			return true;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	return false;
}

static bool wait_for_connect_callback_ran(void)
{
	uint32_t waited = 0;
	while (waited < TEST_WAIT_TOTAL_MS) {
		if (g_connect_cb_ran) {
			return true;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	return false;
}

static bool wait_for_connect_count(int expected)
{
	uint32_t waited = 0;
	while (waited < TEST_WAIT_TOTAL_MS) {
		if (g_connect_count >= expected) {
			return true;
		}
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	return false;
}

static void reset_message_state(void)
{
	g_msg_received = false;
	g_msg_count = 0;
	memset(g_last_topic, 0, sizeof(g_last_topic));
	memset(g_last_payload, 0, sizeof(g_last_payload));
}

static void on_mqtt_message(const char *topic, const char *message,
			    size_t message_len);

static void on_connect_register_persistent(void)
{
	g_connect_cb_subscribed = mqtt_app_subscribe_persistent(
		TEST_PERSISTENT_CALLBACK_TOPIC, 0, on_mqtt_message);
	g_connect_cb_ran = true;
}

static void on_connect_count(void)
{
	g_connect_count++;
}

static bool allow_config_change(const mqtt_config_snapshot_t *candidate)
{
	(void)candidate;
	return true;
}

static void on_mqtt_message(const char *topic, const char *message,
			    size_t message_len)
{
	size_t topic_len = strlen(topic);
	size_t copy_len = message_len < sizeof(g_last_payload) - 1 ?
				  message_len :
				  sizeof(g_last_payload) - 1;

	if (topic_len >= sizeof(g_last_topic)) {
		topic_len = sizeof(g_last_topic) - 1;
	}

	memcpy(g_last_topic, topic, topic_len);
	g_last_topic[topic_len] = '\0';
	memcpy(g_last_payload, message, copy_len);
	g_last_payload[copy_len] = '\0';
	g_msg_count++;
	g_msg_received = true;
}

/* ---- Backend ACK gate (test seam) ------------------------------------------
 * Holds chosen SUBACK/UNSUBACK deliveries so the tests can prove that a
 * blocking operation completes only on its own acknowledgement and that a
 * stale acknowledgement never clears a newer registration. */

static volatile int g_gate_suback_seen;
static volatile int g_gate_unsuback_seen;
static volatile int g_gate_hold_suback_from; /* 0 = never hold */
static volatile int g_gate_hold_unsuback_from;
static volatile bool g_gate_held_suback;
static volatile bool g_gate_held_unsuback;

static bool test_ack_gate(const hq_mqtt_backend_event_t *event)
{
	if (event->type == HQ_MQTT_BACKEND_EVENT_SUBACK) {
		if (g_gate_hold_suback_from > 0 &&
		    ++g_gate_suback_seen >= g_gate_hold_suback_from) {
			g_gate_held_suback = true;
			return true;
		}
		return false;
	}
	if (event->type == HQ_MQTT_BACKEND_EVENT_UNSUBACK) {
		if (g_gate_hold_unsuback_from > 0 &&
		    ++g_gate_unsuback_seen >= g_gate_hold_unsuback_from) {
			g_gate_held_unsuback = true;
			return true;
		}
		return false;
	}
	return false;
}

static volatile bool g_gate_hold_wakeups;
static volatile bool g_gate_held_wakeup;

static bool test_wakeup_gate(const hq_mqtt_backend_event_t *event)
{
	if (event->type == HQ_MQTT_BACKEND_EVENT_WAKEUP && g_gate_hold_wakeups) {
		g_gate_held_wakeup = true;
		return true;
	}
	return false;
}

static void test_gate_install(int hold_suback_from, int hold_unsuback_from)
{
	g_gate_suback_seen = 0;
	g_gate_unsuback_seen = 0;
	g_gate_hold_suback_from = hold_suback_from;
	g_gate_hold_unsuback_from = hold_unsuback_from;
	g_gate_held_suback = false;
	g_gate_held_unsuback = false;
	hq_mqtt_backend_test_install_ack_gate(test_ack_gate);
}

static void test_gate_uninstall(void)
{
	g_gate_hold_wakeups = false;
	hq_mqtt_backend_test_install_ack_gate(NULL);
	hq_mqtt_backend_test_install_wakeup_gate(NULL);
}

static void test_release_held_acks_cb(struct mg_mgr *mgr, void *user)
{
	(void)mgr;
	(void)user;
	hq_mqtt_backend_test_release_held_acks();
}

static void test_release_held_acks(void)
{
	(void)MongooseProcess_Invoke(test_release_held_acks_cb, NULL, 2000U);
}

/* ---- Blocking-operation helper tasks -------------------------------------- */

typedef struct {
	const char *topic;
	uint32_t timeout_ms;
	volatile bool done;
	volatile bool result;
} blocking_op_ctx_t;

static void blocking_subscribe_task(void *arg)
{
	blocking_op_ctx_t *ctx = (blocking_op_ctx_t *)arg;

	ctx->result = mqtt_app_subscribe(ctx->topic, 0, on_mqtt_message,
					 ctx->timeout_ms);
	ctx->done = true;
}

static void blocking_unsubscribe_task(void *arg)
{
	blocking_op_ctx_t *ctx = (blocking_op_ctx_t *)arg;

	ctx->result = mqtt_app_unsubscribe(ctx->topic, ctx->timeout_ms);
	ctx->done = true;
}

static void start_blocking_op(osal_task_id_t *task, const char *name,
			      void (*routine)(void *), blocking_op_ctx_t *ctx)
{
	ctx->done = false;
	ctx->result = false;
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		OSAL_SUCCESS,
		osal_task_create(task, name, routine, ctx, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10U, NULL),
		"Blocking helper task created");
}

static bool wait_for_flag(volatile bool *flag, uint32_t timeout_ms)
{
	uint32_t waited = 0;

	while (waited < timeout_ms) {
		if (*flag)
			return true;
		(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);
		waited += TEST_WAIT_STEP_MS;
	}
	return *flag;
}

void setUp(void)
{
	reset_message_state();
	g_connect_cb_ran = false;
	g_connect_cb_subscribed = false;
	g_connect_count = 0;

	if (!setup_fs()) {
		TEST_FAIL_MESSAGE("MQTT functional filesystem setup failed");
		return;
	}

	MongooseProcess_Init();
}

void tearDown(void)
{
	/* Never leak a gate or a held ACK into the next test: release first so
	 * a helper task blocked on the held acknowledgement can finish before
	 * the app goes away. */
	test_gate_uninstall();
	if (MongooseProcess_IsRunning())
		test_release_held_acks();
	(void)osal_task_delay_ms(TEST_WAIT_STEP_MS);

	mqtt_app_deinit();
	mqtt_app_set_connect_callback(NULL);
	mqtt_app_set_disconnect_callback(NULL);
	mqtt_app_set_config_validation_callback(NULL);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_BEFORE_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_CALLBACK_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_RECONNECT_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_MIXED_A_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_MIXED_B_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_QOS_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_GEN_UNSUB_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_GEN_SUB_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_ORDER_TOPIC);
	MongooseProcess_Deinit();
	teardown_fs();
}

static void configure_test_broker(void)
{
	/* Provision cert files from host FS into OSAL FS */
	TEST_ASSERT_TRUE_MESSAGE(provision_cert_file("ca.crt", "ca.crt"),
				 "CA cert provisioned to OSAL FS");
	TEST_ASSERT_TRUE_MESSAGE(provision_cert_file("client.crt", "client.crt"),
				 "Client cert provisioned to OSAL FS");
	TEST_ASSERT_TRUE_MESSAGE(provision_cert_file("client.key", "client.key"),
				 "Client key provisioned to OSAL FS");

	mqtt_config_init();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_string("mqtts://127.0.0.1:8883",
						       MQTT_CONFIG_VALUE_ADDRESS),
				 "MQTT address set to TLS broker");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_string("hq-mqtt-client",
						       MQTT_CONFIG_VALUE_CLIENT_ID),
				 "MQTT client id set");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_bool(true, MQTT_CONFIG_VALUE_SSL),
				 "MQTT SSL flag enabled");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_bool(true, MQTT_CONFIG_VALUE_SKIP_VERIFY),
				 "MQTT skip verify enabled for local test broker");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_cert_source(MQTT_CERT_SOURCE_FILE_PATH,
							     "ca.crt",
							     MQTT_CONFIG_VALUE_CERT),
				 "CA cert configured");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_cert_source(MQTT_CERT_SOURCE_FILE_PATH,
							     "client.crt",
							     MQTT_CONFIG_VALUE_CLIENT_CERT),
				 "Client cert configured");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_cert_source(MQTT_CERT_SOURCE_FILE_PATH,
							     "client.key",
							     MQTT_CONFIG_VALUE_CLIENT_KEY),
				 "Client key configured");
}

static void connect_to_test_broker(void)
{
	configure_test_broker();

	mqtt_app_init();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connected(true),
				 "MQTT connected to broker");
}

static void test_connect_sub_pub_unsub_and_reconfigure(void)
{
	int initial_count;

	connect_to_test_broker();

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_subscribe(TEST_TOPIC, 0,
						    on_mqtt_message,
						    TEST_TIMEOUT_MS),
				 "Subscribe succeeded");

	g_msg_received = false;
	g_msg_count = 0;
	memset(g_last_topic, 0, sizeof(g_last_topic));
	memset(g_last_payload, 0, sizeof(g_last_payload));

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(TEST_TOPIC,
						    "hello-from-functional-test",
						    0),
				 "Publish succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Received callback on subscribed topic");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_TOPIC, g_last_topic,
					 "Callback topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("hello-from-functional-test",
					 g_last_payload,
					 "Callback payload matches");

	initial_count = g_msg_count;
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_unsubscribe(TEST_TOPIC, TEST_TIMEOUT_MS),
				 "Unsubscribe succeeded");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(TEST_TOPIC,
						    "should-not-be-received",
						    0),
				 "Publish after unsubscribe succeeded");
	(void)osal_task_delay_ms(1500U);
	TEST_ASSERT_EQUAL_INT_MESSAGE(initial_count, g_msg_count,
				      "No callback after unsubscribe");

	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected after deinit");

	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_set_string("hq-mqtt-client-updated",
						       MQTT_CONFIG_VALUE_CLIENT_ID),
				 "Config changed (client id)");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_save(), "Config save succeeded");

	mqtt_app_init();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connected(true),
				 "Connected after applying updated config");

	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after final deinit");
}

static void test_retained_publish_delivered_to_late_subscriber(void)
{
	connect_to_test_broker();

	/* Publish both messages before subscribing: the broker must deliver only
	 * the retained one when the subscription is established later. */
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_publish(TEST_RETAIN_TOPIC,
						  "retained-payload", 0, true),
				 "Retained publish succeeded");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_publish(TEST_NONRETAIN_TOPIC,
						  "nonretained-payload", 0,
						  false),
				 "Non-retained publish succeeded");
	(void)osal_task_delay_ms(500U);

	g_msg_received = false;
	g_msg_count = 0;
	memset(g_last_topic, 0, sizeof(g_last_topic));
	memset(g_last_payload, 0, sizeof(g_last_payload));

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_subscribe(TEST_RETAIN_TOPIC, 0,
						    on_mqtt_message,
						    TEST_TIMEOUT_MS),
				 "Subscribe to retained topic succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Retained message delivered on late subscribe");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_RETAIN_TOPIC, g_last_topic,
					 "Retained callback topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("retained-payload", g_last_payload,
					 "Retained callback payload matches");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_unsubscribe(TEST_RETAIN_TOPIC,
						      TEST_TIMEOUT_MS),
				 "Unsubscribe from retained topic succeeded");

	g_msg_received = false;
	g_msg_count = 0;
	memset(g_last_topic, 0, sizeof(g_last_topic));
	memset(g_last_payload, 0, sizeof(g_last_payload));

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_subscribe(TEST_NONRETAIN_TOPIC, 0,
						    on_mqtt_message,
						    TEST_TIMEOUT_MS),
				 "Subscribe to non-retained topic succeeded");
	(void)osal_task_delay_ms(1500U);
	TEST_ASSERT_FALSE_MESSAGE(g_msg_received,
				  "Non-retained message not delivered later");
	TEST_ASSERT_EQUAL_INT_MESSAGE(0, g_msg_count,
				      "No callback for non-retained topic");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_unsubscribe(TEST_NONRETAIN_TOPIC,
						      TEST_TIMEOUT_MS),
				 "Unsubscribe from non-retained topic succeeded");

	/* Delete the retained message so repeated runs start clean. */
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_publish(TEST_RETAIN_TOPIC, "", 0,
						  true),
				 "Retained clear publish succeeded");
	(void)osal_task_delay_ms(200U);

	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after retain test");
}

static void test_persistent_subscription_registered_before_connect(void)
{
	configure_test_broker();

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_subscribe_persistent(
					 TEST_PERSISTENT_BEFORE_TOPIC, 0,
					 on_mqtt_message),
				 "Persistent subscription registered before connect");

	mqtt_app_init();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connected(true),
				 "MQTT connected with persistent subscription");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_BEFORE_TOPIC,
					 "before-connect", 0),
				 "Publish succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription delivered before connect");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_PERSISTENT_BEFORE_TOPIC,
					 g_last_topic,
					 "Callback topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("before-connect", g_last_payload,
					 "Callback payload matches");

	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_BEFORE_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after persistent test");
}

static void test_persistent_subscription_from_connect_callback(void)
{
	configure_test_broker();

	g_connect_cb_ran = false;
	g_connect_cb_subscribed = false;
	mqtt_app_set_connect_callback(on_connect_register_persistent);

	mqtt_app_init();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connected(true),
				 "MQTT connected with callback registration");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connect_callback_ran(),
				 "Connect callback ran");
	TEST_ASSERT_TRUE_MESSAGE(g_connect_cb_subscribed,
				 "Persistent subscribe succeeded in connect callback");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_CALLBACK_TOPIC,
					 "from-connect-callback", 0),
				 "Publish succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription from callback delivered");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_PERSISTENT_CALLBACK_TOPIC,
					 g_last_topic,
					 "Callback topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("from-connect-callback",
					 g_last_payload,
					 "Callback payload matches");

	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_CALLBACK_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	mqtt_app_set_connect_callback(NULL);
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after callback test");
}

static void test_persistent_subscription_survives_reconnect(void)
{
	connect_to_test_broker();

	mqtt_app_set_connect_callback(on_connect_count);
	mqtt_app_set_config_validation_callback(allow_config_change);

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_subscribe_persistent(
					 TEST_PERSISTENT_RECONNECT_TOPIC, 0,
					 on_mqtt_message),
				 "Persistent subscription registered");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_RECONNECT_TOPIC,
					 "before-reconnect", 0),
				 "Publish succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription delivered before reconnect");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("before-reconnect", g_last_payload,
					 "Callback payload before reconnect");

	g_connect_count = 0;
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_config_set_string("hq-mqtt-client-reconnected",
				       MQTT_CONFIG_VALUE_CLIENT_ID),
		"Config changed to force reconnect");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_save(),
				 "Config save triggers reconnect");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connect_count(1),
				 "Client reconnected after config update");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_connected(true),
				 "Transport usable after reconnect");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_RECONNECT_TOPIC,
					 "after-reconnect", 0),
				 "Publish succeeded after reconnect");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription delivered after reconnect");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_PERSISTENT_RECONNECT_TOPIC,
					 g_last_topic,
					 "Callback topic matches after reconnect");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("after-reconnect", g_last_payload,
					 "Callback payload after reconnect");

	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_RECONNECT_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	mqtt_app_set_connect_callback(NULL);
	mqtt_app_set_config_validation_callback(NULL);
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after reconnect test");
}

static void test_persistent_and_blocking_ops_are_correlated(void)
{
	osal_task_id_t task;
	blocking_op_ctx_t op = { 0 };

	connect_to_test_broker();

	/* Subscribe half: A's persistent SUBACK is delivered while B's blocking
	 * SUBSCRIBE is still waiting for its own; A's ACK must not complete
	 * B's call. */
	test_gate_install(2, 0); /* deliver SUBACK #1 (A's), hold the rest (B's) */
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent(TEST_PERSISTENT_MIXED_A_TOPIC, 0,
					      on_mqtt_message),
		"Persistent subscribe registered");

	op.topic = TEST_PERSISTENT_MIXED_B_TOPIC;
	op.timeout_ms = 2 * TEST_TIMEOUT_MS;
	start_blocking_op(&task, "mqtt_sub_wait", blocking_subscribe_task,
			  &op);

	TEST_ASSERT_TRUE_MESSAGE(
		wait_for_flag(&g_gate_held_suback, TEST_WAIT_TOTAL_MS),
		"B's SUBACK reached the gate");
	/* A's SUBACK has been delivered; an unrelated ACK must not release B. */
	(void)osal_task_delay_ms(TEST_SETTLE_MS);
	TEST_ASSERT_FALSE_MESSAGE(
		op.done, "Blocking subscribe still waits for its own SUBACK");

	test_release_held_acks();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_flag(&op.done, TEST_WAIT_TOTAL_MS),
				 "Blocking subscribe completed after its own SUBACK");
	TEST_ASSERT_TRUE_MESSAGE(op.result,
				  "Blocking subscribe succeeded on its own SUBACK");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_MIXED_A_TOPIC,
					 "persistent-a", 0),
				 "Publish to persistent topic succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription delivered");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_PERSISTENT_MIXED_A_TOPIC,
					 g_last_topic, "Persistent topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("persistent-a", g_last_payload,
					 "Persistent payload matches");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_MIXED_B_TOPIC,
					 "blocking-b", 0),
				 "Publish to blocking topic succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Blocking subscription delivered");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_PERSISTENT_MIXED_B_TOPIC,
					 g_last_topic, "Blocking topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("blocking-b", g_last_payload,
					 "Blocking payload matches");

	/* Unsubscribe half: A's persistent UNSUBACK is delivered while B's
	 * blocking UNSUBSCRIBE still waits for its own; same requirement. */
	test_gate_install(0, 2); /* deliver UNSUBACK #1 (A's), hold the rest (B's) */
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_MIXED_A_TOPIC),
		"Persistent unsubscribe accepted");

	op.topic = TEST_PERSISTENT_MIXED_B_TOPIC;
	op.timeout_ms = 2 * TEST_TIMEOUT_MS;
	start_blocking_op(&task, "mqtt_unsub_wait", blocking_unsubscribe_task,
			  &op);

	TEST_ASSERT_TRUE_MESSAGE(
		wait_for_flag(&g_gate_held_unsuback, TEST_WAIT_TOTAL_MS),
		"B's UNSUBACK reached the gate");
	/* A's UNSUBACK has been delivered; an unrelated ACK must not complete
	 * B's call or remove B's registration early. */
	(void)osal_task_delay_ms(TEST_SETTLE_MS);
	TEST_ASSERT_FALSE_MESSAGE(
		op.done,
		"Blocking unsubscribe still waits for its own UNSUBACK");

	test_release_held_acks();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_flag(&op.done, TEST_WAIT_TOTAL_MS),
				 "Blocking unsubscribe completed after its own UNSUBACK");
	TEST_ASSERT_TRUE_MESSAGE(op.result,
				  "Blocking unsubscribe succeeded on its own UNSUBACK");

	/* B is gone at the broker: no delivery after the blocking unsubscribe. */
	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_post_data(TEST_PERSISTENT_MIXED_B_TOPIC,
				   "after-unsubscribe", 0),
		"Publish after unsubscribe succeeded");
	(void)osal_task_delay_ms(1500U);
	TEST_ASSERT_FALSE_MESSAGE(g_msg_received,
				  "No callback after blocking unsubscribe");

	test_gate_uninstall();
	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after correlation test");
}

static void test_blocking_unsubscribe_keeps_reregistered_subscription(void)
{
	osal_task_id_t task;
	blocking_op_ctx_t op = { 0 };

	connect_to_test_broker();

	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe(TEST_PERSISTENT_GEN_UNSUB_TOPIC, 0,
				   on_mqtt_message, TEST_TIMEOUT_MS),
		"Blocking subscribe succeeded");

	/* Hold the first UNSUBACK: the blocking unsubscribe below stays
	 * outstanding while the topic is re-registered persistently. */
	test_gate_install(0, 1);
	op.topic = TEST_PERSISTENT_GEN_UNSUB_TOPIC;
	op.timeout_ms = 2 * TEST_TIMEOUT_MS;
	start_blocking_op(&task, "mqtt_unsub_gen", blocking_unsubscribe_task,
			  &op);

	TEST_ASSERT_TRUE_MESSAGE(
		wait_for_flag(&g_gate_held_unsuback, TEST_WAIT_TOTAL_MS),
		"UNSUBACK held by the gate");

	/* Re-register the topic while the blocking unsubscribe is still
	 * outstanding: this registration is newer than the one the UNSUBSCRIBE
	 * was issued against, so the later UNSUBACK must not remove it. */
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent(TEST_PERSISTENT_GEN_UNSUB_TOPIC, 0,
					      on_mqtt_message),
		"Topic re-registered while unsubscribe outstanding");
	(void)osal_task_delay_ms(TEST_SETTLE_MS);
	TEST_ASSERT_FALSE_MESSAGE(op.done,
				  "Blocking unsubscribe still outstanding");

	test_release_held_acks();
	TEST_ASSERT_TRUE_MESSAGE(wait_for_flag(&op.done, TEST_WAIT_TOTAL_MS),
				 "Blocking unsubscribe completed");
	TEST_ASSERT_TRUE_MESSAGE(op.result, "Blocking unsubscribe succeeded");

	/* The stale UNSUBACK must not have cleared the newer registration. */
	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_post_data(TEST_PERSISTENT_GEN_UNSUB_TOPIC,
				   "survived-stale-unsuback", 0),
		"Publish after re-registration succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Re-registered subscription still delivers");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("survived-stale-unsuback",
					 g_last_payload,
					 "Payload after stale UNSUBACK matches");

	test_gate_uninstall();
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_GEN_UNSUB_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after unsubscribe generation test");
}

static void test_blocking_subscribe_timeout_keeps_upgraded_registration(void)
{
	osal_task_id_t task;
	blocking_op_ctx_t op = { 0 };

	connect_to_test_broker();

	/* Hold the SUBACKs so the blocking subscribe below cannot complete and
	 * eventually times out. */
	test_gate_install(1, 0);
	op.topic = TEST_PERSISTENT_GEN_SUB_TOPIC;
	op.timeout_ms = 600U;
	start_blocking_op(&task, "mqtt_sub_gen", blocking_subscribe_task, &op);

	TEST_ASSERT_TRUE_MESSAGE(
		wait_for_flag(&g_gate_held_suback, TEST_WAIT_TOTAL_MS),
		"SUBACK held by the gate");

	/* Upgrade the outstanding registration to persistent: the timeout
	 * cleanup of the blocking call must not roll the newer registration
	 * back. */
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent(TEST_PERSISTENT_GEN_SUB_TOPIC, 0,
					      on_mqtt_message),
		"Registration upgraded while subscribe outstanding");

	TEST_ASSERT_TRUE_MESSAGE(wait_for_flag(&op.done, TEST_WAIT_TOTAL_MS),
				 "Blocking subscribe timed out");
	TEST_ASSERT_FALSE_MESSAGE(
		op.result,
		"Blocking subscribe failed: its own SUBACK never arrived");

	/* The upgraded registration survived the timeout cleanup. */
	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_post_data(TEST_PERSISTENT_GEN_SUB_TOPIC,
				   "survived-timeout-cleanup", 0),
		"Publish after timeout succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Upgraded subscription delivers");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("survived-timeout-cleanup",
					 g_last_payload,
					 "Payload after timeout matches");

	test_gate_uninstall();
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_GEN_SUB_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after subscribe generation test");
}

static void test_persistent_reregister_after_queued_unsubscribe(void)
{
	osal_task_id_t task;
	blocking_op_ctx_t op = { 0 };

	connect_to_test_broker();

	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_subscribe(TEST_PERSISTENT_ORDER_TOPIC, 0,
						    on_mqtt_message,
						    TEST_TIMEOUT_MS),
				 "Blocking subscribe succeeded");

	/* Hold WAKEUP deliveries so the blocking UNSUBSCRIBE is queued but the
	 * poll thread has not dispatched it yet. */
	g_gate_hold_wakeups = true;
	g_gate_held_wakeup = false;
	hq_mqtt_backend_test_install_wakeup_gate(test_wakeup_gate);

	op.topic = TEST_PERSISTENT_ORDER_TOPIC;
	op.timeout_ms = 2 * TEST_TIMEOUT_MS;
	start_blocking_op(&task, "mqtt_unsub_order", blocking_unsubscribe_task,
			  &op);

	TEST_ASSERT_TRUE_MESSAGE(
		wait_for_flag(&g_gate_held_wakeup, TEST_WAIT_TOTAL_MS),
		"Unsubscribe wakeup reached the gate");
	TEST_ASSERT_FALSE_MESSAGE(
		op.done, "Unsubscribe command not dispatched while wakeups held");

	/* Re-register after the UNSUBSCRIBE was queued but before it reaches
	 * the broker: the newer SUBSCRIBE must not overtake the older
	 * UNSUBSCRIBE and must leave the topic subscribed. */
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent(TEST_PERSISTENT_ORDER_TOPIC, 0,
					      on_mqtt_message),
		"Topic re-registered while unsubscribe queued");
	(void)osal_task_delay_ms(TEST_SETTLE_MS);
	TEST_ASSERT_FALSE_MESSAGE(
		op.done, "Unsubscribe still queued before wakeups are released");

	g_gate_hold_wakeups = false;
	test_release_held_acks();

	TEST_ASSERT_TRUE_MESSAGE(wait_for_flag(&op.done, TEST_WAIT_TOTAL_MS),
				 "Blocking unsubscribe completed");
	TEST_ASSERT_TRUE_MESSAGE(op.result, "Blocking unsubscribe succeeded");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(
					 TEST_PERSISTENT_ORDER_TOPIC,
					 "after-queued-unsubscribe", 0),
				 "Publish after queued unsubscribe succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Re-registered subscription delivers after unsubscribe");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(TEST_PERSISTENT_ORDER_TOPIC,
					 g_last_topic,
					 "Callback topic matches");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("after-queued-unsubscribe",
					 g_last_payload,
					 "Callback payload matches");

	test_gate_uninstall();
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_ORDER_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	TEST_ASSERT_FALSE_MESSAGE(
		mqtt_app_is_connected(),
		"Disconnected cleanly after queued-unsubscribe ordering test");
}

static void test_persistent_reregister_updates_qos_without_reconnect(void)
{
	connect_to_test_broker();
	mqtt_app_set_connect_callback(on_connect_count);
	g_connect_count = 0;

	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent(TEST_PERSISTENT_QOS_TOPIC, 0,
					      on_mqtt_message),
		"Persistent subscribe registered with QoS 0");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(TEST_PERSISTENT_QOS_TOPIC,
						    "qos-0", 0),
				 "Publish succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription delivered");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("qos-0", g_last_payload,
					 "Payload before QoS update matches");

	/* Re-registering the same topic with a new QoS must send the SUBSCRIBE
	 * immediately on the live session, without waiting for a reconnect. */
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent(TEST_PERSISTENT_QOS_TOPIC, 1,
					      on_mqtt_message),
		"Persistent re-registration with QoS 1 succeeded");

	reset_message_state();
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_post_data(TEST_PERSISTENT_QOS_TOPIC,
						    "qos-1", 1),
				 "Publish after QoS update succeeded");
	TEST_ASSERT_TRUE_MESSAGE(wait_for_message(),
				 "Persistent subscription delivered after QoS update");
	TEST_ASSERT_EQUAL_STRING_MESSAGE("qos-1", g_last_payload,
					 "Payload after QoS update matches");
	TEST_ASSERT_EQUAL_INT_MESSAGE(0, g_connect_count,
			       "QoS update did not require a reconnect");

	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_unsubscribe_persistent(TEST_PERSISTENT_QOS_TOPIC),
		"Persistent unsubscribe succeeded");
	mqtt_app_deinit();
	mqtt_app_set_connect_callback(NULL);
	TEST_ASSERT_FALSE_MESSAGE(mqtt_app_is_connected(),
				  "Disconnected cleanly after QoS update test");
}

static void mqtt_functional_tests_run(void)
{
	RUN_TEST(test_connect_sub_pub_unsub_and_reconfigure);
	RUN_TEST(test_retained_publish_delivered_to_late_subscriber);
	RUN_TEST(test_persistent_subscription_registered_before_connect);
	RUN_TEST(test_persistent_subscription_from_connect_callback);
	RUN_TEST(test_persistent_subscription_survives_reconnect);
	RUN_TEST(test_persistent_and_blocking_ops_are_correlated);
	RUN_TEST(test_blocking_unsubscribe_keeps_reregistered_subscription);
	RUN_TEST(test_blocking_subscribe_timeout_keeps_upgraded_registration);
	RUN_TEST(test_persistent_reregister_after_queued_unsubscribe);
	RUN_TEST(test_persistent_reregister_updates_qos_without_reconnect);
}

#ifdef ESP_PLATFORM
void app_main(void)
{
	UNITY_BEGIN();
	mqtt_functional_tests_run();
	UNITY_END();
}
#else
int main(void)
{
	UNITY_BEGIN();
	mqtt_functional_tests_run();
	return UNITY_END();
}
#endif