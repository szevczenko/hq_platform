/*
 * MQTT subscription bound tests (compiled at CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS=64).
 *
 * The registry must accept exactly the configured number of distinct filters
 * and reject the next one without corrupting an existing slot.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hq_config.h"
#include "mqtt_app.h"
#include "unity.h"

#if CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS != 64
#error "mqtt_max_subscriptions_test.c must be compiled at the maximum bound"
#endif

#define TEST_MAX_SUBSCRIPTIONS CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS

static void on_message(const char *topic, const char *message,
		       size_t message_len)
{
	(void)topic;
	(void)message;
	(void)message_len;
}

static void make_topic(char *buffer, size_t buffer_size, int index)
{
	(void)snprintf(buffer, buffer_size, "hq/test/max/%d", index);
}

void setUp(void)
{
}

void tearDown(void)
{
}

static void test_registry_accepts_configured_maximum(void)
{
	char topic[64];

	for (int i = 0; i < TEST_MAX_SUBSCRIPTIONS; i++) {
		make_topic(topic, sizeof(topic), i);
		TEST_ASSERT_TRUE_MESSAGE(
			mqtt_app_subscribe_persistent(topic, 0, on_message),
			"subscription accepted up to the configured bound");
	}

	make_topic(topic, sizeof(topic), TEST_MAX_SUBSCRIPTIONS);
	TEST_ASSERT_FALSE_MESSAGE(
		mqtt_app_subscribe_persistent(topic, 0, on_message),
		"subscription beyond the configured bound is rejected");

	for (int i = 0; i < TEST_MAX_SUBSCRIPTIONS; i++) {
		make_topic(topic, sizeof(topic), i);
		TEST_ASSERT_TRUE_MESSAGE(
			mqtt_app_unsubscribe_persistent(topic),
			"registered subscription can be removed");
	}
}

static void test_registry_recovers_slots_after_removal(void)
{
	char topic[64];

	for (int i = 0; i < TEST_MAX_SUBSCRIPTIONS; i++) {
		make_topic(topic, sizeof(topic), i);
		TEST_ASSERT_TRUE_MESSAGE(
			mqtt_app_subscribe_persistent(topic, 0, on_message),
			"subscription accepted up to the configured bound");
	}

	make_topic(topic, sizeof(topic), 0);
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_unsubscribe_persistent(topic),
				 "first subscription removed");
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_subscribe_persistent("hq/test/max/replacement", 0,
					      on_message),
		"freed slot is reusable");

	for (int i = 1; i < TEST_MAX_SUBSCRIPTIONS; i++) {
		make_topic(topic, sizeof(topic), i);
		TEST_ASSERT_TRUE(mqtt_app_unsubscribe_persistent(topic));
	}
	TEST_ASSERT_TRUE(
		mqtt_app_unsubscribe_persistent("hq/test/max/replacement"));
}

static void mqtt_max_subscription_tests_run(void)
{
	RUN_TEST(test_registry_accepts_configured_maximum);
	RUN_TEST(test_registry_recovers_slots_after_removal);
}

int main(void)
{
	UNITY_BEGIN();
	mqtt_max_subscription_tests_run();
	return UNITY_END();
}
