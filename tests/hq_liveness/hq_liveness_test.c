/*
 * hq_liveness unit tests.
 *
 * The clock and the persistent manual-mode flag are injected doubles, so the
 * complete watchdog behaviour (timeout, refresh, manual mode, restart restore
 * and 32-bit wrap-around) is verified without real time and without I/O.
 */

#include <stdbool.h>
#include <stdint.h>

#include "hq_liveness.h"
#include "unity.h"

typedef struct {
	uint32_t now_ms;
} fake_clock_t;

typedef struct {
	bool manual;
	unsigned load_count;
	unsigned save_count;
	bool fail_save;
} fake_store_t;

typedef struct {
	unsigned calls;
	hq_liveness_policy_t last_policy;
	hq_liveness_t *last_instance;
} timeout_recorder_t;

static uint32_t fake_clock_now(void *context)
{
	return ((fake_clock_t *)context)->now_ms;
}

static bool fake_store_load(void *context, bool *manual)
{
	fake_store_t *store = (fake_store_t *)context;

	store->load_count++;
	*manual = store->manual;
	return true;
}

static bool fake_store_save(void *context, bool manual)
{
	fake_store_t *store = (fake_store_t *)context;

	store->save_count++;
	if (store->fail_save) {
		return false;
	}
	store->manual = manual;
	return true;
}

static void timeout_recorder_cb(hq_liveness_t *liveness, hq_liveness_policy_t policy,
				void *user_data)
{
	timeout_recorder_t *recorder = (timeout_recorder_t *)user_data;

	recorder->calls++;
	recorder->last_policy = policy;
	recorder->last_instance = liveness;
}

static hq_liveness_status_t make_liveness(hq_liveness_t *liveness, fake_clock_t *clock,
				      timeout_recorder_t *recorder,
				      uint32_t timeout_ms,
				      hq_liveness_policy_t policy,
				      const hq_liveness_store_t *store)
{
	static hq_liveness_clock_t clock_iface;

	clock_iface.now_ms = fake_clock_now;
	clock_iface.context = clock;

	hq_liveness_config_t config = {
		.clock = &clock_iface,
		.store = store,
		.on_timeout = timeout_recorder_cb,
		.on_timeout_user_data = recorder,
		.timeout_ms = timeout_ms,
		.policy = policy,
	};

	return hq_liveness_init(liveness, &config);
}

static void test_timeout_fires_callback_at_deadline(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 1000,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));

	clock.now_ms = 999;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_STATE_NORMAL,
			      hq_liveness_get_state(&liveness));

	clock.now_ms = 1000;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_STATE_TIMED_OUT,
			      hq_liveness_get_state(&liveness));
	TEST_ASSERT_TRUE(hq_liveness_is_timed_out(&liveness));
}

static void test_heartbeat_refresh_prevents_timeout(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 1000,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));

	clock.now_ms = 800;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_heartbeat(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);

	clock.now_ms = 1700;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);

	clock.now_ms = 1800;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
}

static void test_heartbeat_after_timeout_recovers(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 500,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));

	clock.now_ms = 500;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_TRUE(hq_liveness_is_timed_out(&liveness));

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_heartbeat(&liveness));
	TEST_ASSERT_FALSE(hq_liveness_is_timed_out(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_STATE_NORMAL,
			      hq_liveness_get_state(&liveness));

	clock.now_ms = 999;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
}

static void test_manual_mode_never_expires(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      hq_liveness_set_manual(&liveness, true));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_STATE_MANUAL,
			      hq_liveness_get_state(&liveness));

	clock.now_ms = 10000000u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);
	TEST_ASSERT_FALSE(hq_liveness_is_timed_out(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_STATE_MANUAL,
			      hq_liveness_get_state(&liveness));
}

static void test_manual_flag_restored_after_restart(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	fake_store_t store = { .manual = false };
	hq_liveness_store_t store_iface = {
		.context = &store,
		.load_manual = fake_store_load,
		.save_manual = fake_store_save,
	};
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE,
					  &store_iface));
	TEST_ASSERT_FALSE(hq_liveness_is_manual(&liveness));

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      hq_liveness_set_manual(&liveness, true));
	TEST_ASSERT_TRUE(store.manual);
	TEST_ASSERT_EQUAL_UINT(1, store.save_count);

	/* Simulated restart: a fresh instance restores the persisted flag. */
	hq_liveness_t restarted;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&restarted, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE,
					  &store_iface));
	TEST_ASSERT_TRUE(hq_liveness_is_manual(&restarted));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_STATE_MANUAL,
			      hq_liveness_get_state(&restarted));
	TEST_ASSERT_EQUAL_UINT(2, store.load_count);

	clock.now_ms = 1000000u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&restarted));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);
}

static void test_manual_disable_is_persisted(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	fake_store_t store = { .manual = true };
	hq_liveness_store_t store_iface = {
		.context = &store,
		.load_manual = fake_store_load,
		.save_manual = fake_store_save,
	};
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE,
					  &store_iface));
	TEST_ASSERT_TRUE(hq_liveness_is_manual(&liveness));

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      hq_liveness_set_manual(&liveness, false));
	TEST_ASSERT_FALSE(store.manual);
	TEST_ASSERT_FALSE(hq_liveness_is_manual(&liveness));

	clock.now_ms = 100;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
}

static void test_store_failure_keeps_state(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	fake_store_t store = { .manual = false, .fail_save = true };
	hq_liveness_store_t store_iface = {
		.context = &store,
		.load_manual = fake_store_load,
		.save_manual = fake_store_save,
	};
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE,
					  &store_iface));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_STORE,
			      hq_liveness_set_manual(&liveness, true));
	TEST_ASSERT_FALSE(hq_liveness_is_manual(&liveness));
}

static void test_timeout_wraparound_uint32(void)
{
	fake_clock_t clock = { .now_ms = 0xFFFFFC00u };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 1000,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));

	/* 512 ms later, before the counter overflows: no timeout. */
	clock.now_ms = 0xFFFFFE00u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);

	/* The counter wrapped to 0; total elapsed is 1024 ms >= 1000 ms. */
	clock.now_ms = 0x00000000u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
	TEST_ASSERT_TRUE(hq_liveness_is_timed_out(&liveness));
}

static void test_heartbeat_crosses_wraparound(void)
{
	fake_clock_t clock = { .now_ms = 0xFFFFFF00u };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 1000,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));

	clock.now_ms = 0x00000100u; /* 512 ms elapsed across the wrap */
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_heartbeat(&liveness));

	clock.now_ms = 0x00000400u; /* another 768 ms: still below 1000 ms */
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);

	clock.now_ms = 0x00000500u; /* 1024 ms since the heartbeat */
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
}

static void test_default_timeout_is_sixty_seconds(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 0,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));
	TEST_ASSERT_EQUAL_UINT(HQ_LIVENESS_DEFAULT_TIMEOUT_MS,
			       hq_liveness_get_timeout_ms(&liveness));
	TEST_ASSERT_EQUAL_UINT(60000u, hq_liveness_get_timeout_ms(&liveness));

	clock.now_ms = 59999u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);

	clock.now_ms = 60000u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
}

static void test_callback_fires_once_per_timeout(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));

	clock.now_ms = 100;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	clock.now_ms = 5000;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_reset(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);

	clock.now_ms = 5100;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(2, recorder.calls);
}

static void test_policy_passed_to_callback(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 10,
					  HQ_LIVENESS_POLICY_FAIL_SECURE, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_POLICY_FAIL_SECURE,
			      hq_liveness_get_policy(&liveness));

	clock.now_ms = 10;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_POLICY_FAIL_SECURE,
			      recorder.last_policy);
	TEST_ASSERT_EQUAL_PTR(&liveness, recorder.last_instance);
}

static void test_manual_exit_restarts_watchdog(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      hq_liveness_set_manual(&liveness, true));

	clock.now_ms = 100000u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      hq_liveness_set_manual(&liveness, false));

	clock.now_ms = 100099u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(0, recorder.calls);

	clock.now_ms = 100100u;
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK, hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_UINT(1, recorder.calls);
}

static void test_invalid_configuration_rejected(void)
{
	hq_liveness_t liveness;
	hq_liveness_config_t config = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_INVALID_ARGUMENT,
			      hq_liveness_init(&liveness, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_INVALID_ARGUMENT,
			      hq_liveness_init(&liveness, &config));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_NOT_INITIALIZED,
			      hq_liveness_init(NULL, &config));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_NOT_INITIALIZED,
			      hq_liveness_poll(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_NOT_INITIALIZED,
			      hq_liveness_heartbeat(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_POLICY_FAIL_SAFE,
			      hq_liveness_get_policy(NULL));
}

static void test_deinit_clears_instance(void)
{
	fake_clock_t clock = { .now_ms = 0 };
	timeout_recorder_t recorder = { 0 };
	hq_liveness_t liveness;

	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_OK,
			      make_liveness(&liveness, &clock, &recorder, 100,
					  HQ_LIVENESS_POLICY_FAIL_SAFE, NULL));
	hq_liveness_deinit(&liveness);
	TEST_ASSERT_FALSE(hq_liveness_is_manual(&liveness));
	TEST_ASSERT_FALSE(hq_liveness_is_timed_out(&liveness));
	TEST_ASSERT_EQUAL_INT(HQ_LIVENESS_ERR_NOT_INITIALIZED,
			      hq_liveness_poll(&liveness));
	hq_liveness_deinit(NULL);
}

void setUp(void)
{
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_timeout_fires_callback_at_deadline);
	RUN_TEST(test_heartbeat_refresh_prevents_timeout);
	RUN_TEST(test_heartbeat_after_timeout_recovers);
	RUN_TEST(test_manual_mode_never_expires);
	RUN_TEST(test_manual_flag_restored_after_restart);
	RUN_TEST(test_manual_disable_is_persisted);
	RUN_TEST(test_store_failure_keeps_state);
	RUN_TEST(test_timeout_wraparound_uint32);
	RUN_TEST(test_heartbeat_crosses_wraparound);
	RUN_TEST(test_default_timeout_is_sixty_seconds);
	RUN_TEST(test_callback_fires_once_per_timeout);
	RUN_TEST(test_policy_passed_to_callback);
	RUN_TEST(test_manual_exit_restarts_watchdog);
	RUN_TEST(test_invalid_configuration_rejected);
	RUN_TEST(test_deinit_clears_instance);
	return UNITY_END();
}
