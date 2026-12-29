/*
 * SUBACK result tests.
 *
 * POSIX only.  Exercises the real mqtt_app against an in-process mongoose MQTT
 * broker that refuses every filter containing "refused" (the SUBACK failure code
 * a broker ACL produces), so no external broker is required.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "mongoose.h"
#include "mongoose_process.h"
#include "mqtt_app.h"
#include "mqtt_backend.h"
#include "mqtt_config.h"
#include "osal_task.h"
#include "unity.h"

#define GRANTED_TOPIC "hq/test/granted"
#define REFUSED_TOPIC "hq/test/refused"
#define WAIT_STEP_MS 10u
#define WAIT_TOTAL_MS 10000u

static struct mg_mgr s_broker_mgr;
static struct mg_connection *s_broker_client;
static pthread_t s_broker_thread;
static int s_broker_port;
static volatile bool s_broker_stop;
static volatile bool s_broker_drop;
static volatile bool s_broker_grant_all;
/* The broker stops reading, and says when it has. */
static volatile bool s_broker_pause;
static volatile bool s_broker_paused;
/* SUBSCRIBE packets the broker received per topic. */
static volatile int s_granted_requests;
static volatile int s_refused_requests;

/* The client sends one filter per SUBSCRIBE: fixed header, remaining length,
 * packet id, topic length, topic, requested QoS. */
static void broker_suback(struct mg_connection *nc, struct mg_mqtt_message *mm)
{
	const uint8_t *packet = (const uint8_t *)mm->dgram.buf;
	size_t offset = 1;
	struct mg_str topic;
	uint8_t qos;
	uint8_t reply[3];

	while ((packet[offset++] & 0x80u) != 0u) {
	}
	offset += 2;
	topic = mg_str_n(mm->dgram.buf + offset + 2,
			 ((size_t)packet[offset] << 8) | packet[offset + 1]);
	qos = packet[offset + 2 + topic.len];
	reply[0] = (uint8_t)(mm->id >> 8);
	reply[1] = (uint8_t)(mm->id & 0xffu);
	reply[2] = qos;
	if (mg_strcmp(topic, mg_str(REFUSED_TOPIC)) == 0) {
		s_refused_requests++;
		if (!s_broker_grant_all)
			reply[2] = 0x80u;
	} else {
		s_granted_requests++;
	}
	mg_mqtt_send_header(nc, MQTT_CMD_SUBACK, 0, sizeof(reply));
	(void)mg_send(nc, reply, sizeof(reply));
}

static void broker_ev_handler(struct mg_connection *nc, int ev, void *ev_data)
{
	if (ev == MG_EV_ACCEPT) {
		s_broker_client = nc;
	} else if (ev == MG_EV_CLOSE && nc == s_broker_client) {
		s_broker_client = NULL;
	} else if (ev == MG_EV_MQTT_CMD) {
		struct mg_mqtt_message *mm = ev_data;

		if (mm->cmd == MQTT_CMD_CONNECT)
			(void)mg_send(nc, "\x20\x02\x00\x00", 4);
		else if (mm->cmd == MQTT_CMD_SUBSCRIBE)
			broker_suback(nc, mm);
	}
}

static void *broker_thread_fn(void *arg)
{
	(void)arg;
	while (!s_broker_stop) {
		if (s_broker_drop && s_broker_client != NULL) {
			s_broker_client->is_closing = 1;
			s_broker_drop = false;
		}
		s_broker_paused = s_broker_pause;
		if (s_broker_paused)
			(void)osal_task_delay_ms(WAIT_STEP_MS);
		else
			mg_mgr_poll(&s_broker_mgr, 10);
	}
	mg_mgr_free(&s_broker_mgr);
	return NULL;
}

static void on_message(const char *topic, const char *message,
		       size_t message_len)
{
	(void)topic;
	(void)message;
	(void)message_len;
}

static bool wait_for_count(volatile int *counter, int expected)
{
	for (uint32_t waited = 0; waited < WAIT_TOTAL_MS;
	     waited += WAIT_STEP_MS) {
		if (*counter >= expected)
			return true;
		(void)osal_task_delay_ms(WAIT_STEP_MS);
	}
	return false;
}

static bool wait_for_state(const char *topic, mqtt_subscription_state_t state)
{
	for (uint32_t waited = 0; waited < WAIT_TOTAL_MS;
	     waited += WAIT_STEP_MS) {
		if (mqtt_app_subscription_state(topic) == state)
			return true;
		(void)osal_task_delay_ms(WAIT_STEP_MS);
	}
	return false;
}

static mqtt_publish_state_t wait_for_publish(mqtt_publish_ticket_t ticket)
{
	mqtt_publish_state_t state = MQTT_PUBLISH_PENDING;

	for (uint32_t waited = 0;
	     waited < WAIT_TOTAL_MS && state == MQTT_PUBLISH_PENDING;
	     waited += WAIT_STEP_MS) {
		(void)osal_task_delay_ms(WAIT_STEP_MS);
		state = mqtt_app_publish_state(ticket);
	}
	return state;
}

static void start_client(void)
{
	mqtt_connection_policy_t policy = {
		.keepalive_sec = 60,
		.reconnect_initial_delay_ms = 1000,
		.reconnect_max_delay_ms = 1000,
	};
	char address[64];

	(void)snprintf(address, sizeof(address), "mqtt://127.0.0.1:%d",
		       s_broker_port);
	mqtt_config_init();
	TEST_ASSERT_TRUE(
		mqtt_config_set_string(address, MQTT_CONFIG_VALUE_ADDRESS));
	mqtt_app_set_connection_policy(&policy);
	mqtt_app_init();
}

void setUp(void)
{
	struct mg_connection *listener;

	s_broker_stop = false;
	s_broker_drop = false;
	s_broker_grant_all = false;
	s_broker_pause = false;
	s_broker_paused = false;
	s_broker_client = NULL;
	s_granted_requests = 0;
	s_refused_requests = 0;
	mg_mgr_init(&s_broker_mgr);
	listener = mg_mqtt_listen(&s_broker_mgr, "tcp://127.0.0.1:0",
				  broker_ev_handler, NULL);
	TEST_ASSERT_NOT_NULL(listener);
	s_broker_port = mg_ntohs(listener->loc.port);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&s_broker_thread, NULL,
						broker_thread_fn, NULL));
	MongooseProcess_Init();
}

void tearDown(void)
{
	(void)mqtt_app_unsubscribe_persistent(GRANTED_TOPIC);
	(void)mqtt_app_unsubscribe_persistent(REFUSED_TOPIC);
	mqtt_app_deinit();
	MongooseProcess_Deinit();
	s_broker_stop = true;
	(void)pthread_join(s_broker_thread, NULL);
}

static void test_refusal_is_reported_and_retried_on_reconnect(void)
{
	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_NONE,
			      mqtt_app_subscription_state(REFUSED_TOPIC));
	TEST_ASSERT_TRUE(mqtt_app_subscribe_persistent(GRANTED_TOPIC, 1,
						       on_message));
	TEST_ASSERT_TRUE(mqtt_app_subscribe_persistent(REFUSED_TOPIC, 1,
						       on_message));
	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_PENDING,
			      mqtt_app_subscription_state(REFUSED_TOPIC));
	start_client();

	TEST_ASSERT_TRUE(
		wait_for_state(GRANTED_TOPIC, MQTT_SUBSCRIPTION_ACTIVE));
	TEST_ASSERT_TRUE(
		wait_for_state(REFUSED_TOPIC, MQTT_SUBSCRIPTION_REFUSED));

	s_broker_drop = true;
	TEST_ASSERT_TRUE(wait_for_count(&s_refused_requests, 2));
	TEST_ASSERT_TRUE(wait_for_count(&s_granted_requests, 2));
	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_REFUSED,
			      mqtt_app_subscription_state(REFUSED_TOPIC));

	/* The ACL was fixed: the next session is granted. */
	s_broker_grant_all = true;
	s_broker_drop = true;
	TEST_ASSERT_TRUE(
		wait_for_state(REFUSED_TOPIC, MQTT_SUBSCRIPTION_ACTIVE));
}

static void test_refused_blocking_subscribe_fails(void)
{
	start_client();
	for (uint32_t waited = 0;
	     !mqtt_app_is_connected() && waited < WAIT_TOTAL_MS;
	     waited += WAIT_STEP_MS)
		(void)osal_task_delay_ms(WAIT_STEP_MS);

	TEST_ASSERT_FALSE(
		mqtt_app_subscribe(REFUSED_TOPIC, 1, on_message, 5000));
	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_NONE,
			      mqtt_app_subscription_state(REFUSED_TOPIC));
}

static void test_subscribe_not_sent_on_reconnect_is_retried(void)
{
	TEST_ASSERT_TRUE(mqtt_app_subscribe_persistent(GRANTED_TOPIC, 1,
						       on_message));
	start_client();
	TEST_ASSERT_TRUE(
		wait_for_state(GRANTED_TOPIC, MQTT_SUBSCRIPTION_ACTIVE));

	hq_mqtt_backend_test_fail_subscribes(1);
	s_broker_drop = true;

	TEST_ASSERT_TRUE(wait_for_count(&s_granted_requests, 2));
	TEST_ASSERT_TRUE(
		wait_for_state(GRANTED_TOPIC, MQTT_SUBSCRIPTION_ACTIVE));
}

/* A successful publish only queued the message: a tracked one tells whether
 * the broker acknowledged it or the session ended first. */
static void test_a_tracked_publication_reports_delivery_or_loss(void)
{
	mqtt_publish_ticket_t ticket = 0;

	TEST_ASSERT_TRUE(mqtt_app_subscribe_persistent(GRANTED_TOPIC, 1,
						       on_message));
	start_client();
	TEST_ASSERT_TRUE(
		wait_for_state(GRANTED_TOPIC, MQTT_SUBSCRIPTION_ACTIVE));

	TEST_ASSERT_TRUE(mqtt_app_publish_tracked("hq/test/pub", "a", false,
						  &ticket));
	TEST_ASSERT_EQUAL_INT(MQTT_PUBLISH_DELIVERED, wait_for_publish(ticket));
	/* Reported once. */
	TEST_ASSERT_EQUAL_INT(MQTT_PUBLISH_LOST,
			      mqtt_app_publish_state(ticket));

	/* Sent, never read: the session drops with the PUBACK outstanding. */
	s_broker_pause = true;
	while (!s_broker_paused)
		(void)osal_task_delay_ms(1);
	TEST_ASSERT_TRUE(mqtt_app_publish_tracked("hq/test/pub", "b", false,
						  &ticket));
	(void)osal_task_delay_ms(100);
	TEST_ASSERT_EQUAL_INT(MQTT_PUBLISH_PENDING,
			      mqtt_app_publish_state(ticket));
	s_broker_drop = true;
	s_broker_pause = false;
	TEST_ASSERT_EQUAL_INT(MQTT_PUBLISH_LOST, wait_for_publish(ticket));

	/* Accepted without a session: the transport thread discards it. */
	for (uint32_t waited = 0;
	     waited < WAIT_TOTAL_MS && mqtt_app_is_connected();
	     waited += WAIT_STEP_MS)
		(void)osal_task_delay_ms(WAIT_STEP_MS);
	TEST_ASSERT_TRUE(mqtt_app_publish_tracked("hq/test/pub", "c", false,
						  &ticket));
	TEST_ASSERT_EQUAL_INT(MQTT_PUBLISH_LOST, wait_for_publish(ticket));
}

/* A ticket nobody will read is given back, pending or not. */
static void test_a_released_publication_frees_its_room(void)
{
	mqtt_publish_ticket_t tickets[MQTT_APP_TRACKED_PUBLISHES_MAX];
	mqtt_publish_ticket_t extra = 0;

	TEST_ASSERT_TRUE(mqtt_app_subscribe_persistent(GRANTED_TOPIC, 1,
						       on_message));
	start_client();
	TEST_ASSERT_TRUE(
		wait_for_state(GRANTED_TOPIC, MQTT_SUBSCRIPTION_ACTIVE));

	/* No PUBACK arrives, so every entry stays pending. */
	s_broker_pause = true;
	while (!s_broker_paused)
		(void)osal_task_delay_ms(1);
	for (size_t i = 0; i < MQTT_APP_TRACKED_PUBLISHES_MAX; i++) {
		/* The command queue is shorter than the table. */
		(void)osal_task_delay_ms(20);
		TEST_ASSERT_TRUE(mqtt_app_publish_tracked("hq/test/pub", "r",
							  false, &tickets[i]));
	}
	(void)osal_task_delay_ms(100);
	TEST_ASSERT_FALSE(mqtt_app_publish_tracked("hq/test/pub", "r", false,
						   &extra));

	mqtt_app_publish_release(tickets[0]);
	TEST_ASSERT_EQUAL_INT(MQTT_PUBLISH_LOST,
			      mqtt_app_publish_state(tickets[0]));
	TEST_ASSERT_TRUE(mqtt_app_publish_tracked("hq/test/pub", "r", false,
						  &extra));
	s_broker_pause = false;
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_refusal_is_reported_and_retried_on_reconnect);
	RUN_TEST(test_refused_blocking_subscribe_fails);
	RUN_TEST(test_subscribe_not_sent_on_reconnect_is_retried);
	RUN_TEST(test_a_tracked_publication_reports_delivery_or_loss);
	RUN_TEST(test_a_released_publication_frees_its_room);
	return UNITY_END();
}
