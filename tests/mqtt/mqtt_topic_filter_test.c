/*
 * MQTT topic filter matcher tests
 */

#include <stdbool.h>
#include <stddef.h>

#include "mqtt_topic_filter.h"
#include "unity.h"

void setUp(void)
{
}

void tearDown(void)
{
}

static void test_exact_topic_matches_only_itself(void)
{
	TEST_ASSERT_TRUE(mqtt_topic_matches("hq/v1/site/device/cmd", "hq/v1/site/device/cmd"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("hq/v1/site/device/cmd", "hq/v1/site/device/state"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("hq/v1/site/device/cmd", "hq/v1/site/device/cmd/x"));
}

static void test_plus_matches_exactly_one_level(void)
{
	TEST_ASSERT_TRUE(mqtt_topic_matches("hq/v1/site/device/cmd/+", "hq/v1/site/device/cmd/on"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("hq/v1/+/device/cmd/+", "hq/v1/site/device/cmd/on"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("a/+", "a/"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("+/+", "a/b"));

	/* One wildcard consumes one level, never two. */
	TEST_ASSERT_FALSE(mqtt_topic_matches("hq/v1/site/device/cmd/+",
					     "hq/v1/site/device/cmd/on/extra"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("hq/v1/+/device", "hq/v1/site/device/extra"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/+", "a"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("+", "a/b"));
}

static void test_trailing_hash_matches_remaining_levels(void)
{
	TEST_ASSERT_TRUE(mqtt_topic_matches("hq/v1/site/#", "hq/v1/site"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("hq/v1/site/#", "hq/v1/site/device"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("hq/v1/site/#", "hq/v1/site/device/cmd/on"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("#", "any/topic/at/all"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("a/b/#", "a/b"));
	TEST_ASSERT_TRUE(mqtt_topic_matches("a/b/#", "a/b/c/d"));
}

static void test_hash_does_not_match_a_different_prefix(void)
{
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/b/#", "a/bc"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/b/#", "a/c"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/b/#", "x/a/b"));
}

static void test_wildcards_do_not_cross_level_separator(void)
{
	/* '+' matches inside one level only; a slash ends the match. */
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/+/c", "a/b/x/c"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/+", "a/b/c"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("+", "a/b"));
	/* A '#' is valid only where it can consume the remaining levels. */
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/#", "b/a/c"));
}

static void test_null_arguments_do_not_match(void)
{
	TEST_ASSERT_FALSE(mqtt_topic_matches(NULL, "a/b"));
	TEST_ASSERT_FALSE(mqtt_topic_matches("a/#", NULL));
	TEST_ASSERT_FALSE(mqtt_topic_matches(NULL, NULL));
}

static void mqtt_topic_filter_tests_run(void)
{
	RUN_TEST(test_exact_topic_matches_only_itself);
	RUN_TEST(test_plus_matches_exactly_one_level);
	RUN_TEST(test_trailing_hash_matches_remaining_levels);
	RUN_TEST(test_hash_does_not_match_a_different_prefix);
	RUN_TEST(test_wildcards_do_not_cross_level_separator);
	RUN_TEST(test_null_arguments_do_not_match);
}

#ifdef ESP_PLATFORM
void app_main(void)
#else
int main(void)
#endif
{
	UNITY_BEGIN();

	mqtt_topic_filter_tests_run();

#ifndef ESP_PLATFORM
	return UNITY_END();
#else
	UNITY_END();
#endif
}
