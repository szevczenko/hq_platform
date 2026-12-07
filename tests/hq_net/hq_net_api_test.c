/*
 * Public hq_net API contract test.
 *
 * This translation unit includes only hq_net.h: the generic network service
 * API must not expose or require a backend-specific (Wi-Fi) header. The test
 * exercises the backend-independent argument validation and state queries;
 * the link itself is provided by whichever backend the profile compiled.
 */

#include <stdbool.h>

#include "hq_net.h"
#include "unity.h"

void setUp(void)
{
}

void tearDown(void)
{
}

static void test_backend_values_are_stable(void)
{
	TEST_ASSERT_EQUAL_INT(0, HQ_NET_BACKEND_WIFI);
	TEST_ASSERT_EQUAL_INT(1, HQ_NET_BACKEND_ETH);
}

static void test_start_rejects_missing_arguments(void)
{
	static const hq_net_callbacks_t callbacks = {
		.on_connected = NULL,
		.on_disconnected = NULL,
	};
	static const hq_net_config_t config = {
		.backend = HQ_NET_BACKEND_WIFI,
		.backend_config = NULL,
	};

	TEST_ASSERT_EQUAL_INT(HQ_NET_ERR_INVALID_ARGUMENT,
			      hq_net_start(NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_NET_ERR_INVALID_ARGUMENT,
			      hq_net_start(&config, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_NET_ERR_INVALID_ARGUMENT,
			      hq_net_start(&config, &callbacks));
}

static void test_state_queries_before_start(void)
{
	TEST_ASSERT_FALSE(hq_net_is_connected());
	TEST_ASSERT_FALSE(hq_net_wait_connected(0u));
	hq_net_stop();
	TEST_ASSERT_EQUAL_INT(HQ_NET_OK, hq_net_reconnect());
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_backend_values_are_stable);
	RUN_TEST(test_start_rejects_missing_arguments);
	RUN_TEST(test_state_queries_before_start);
	return UNITY_END();
}
