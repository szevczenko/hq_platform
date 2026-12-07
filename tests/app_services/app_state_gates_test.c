/**
 * @file app_state_gates_test.c
 * @brief hq_app_state gate matrix (full, no-network, heartbeat-only)
 *
 * The same test source is compiled three times with different
 * CONFIG_HQ_APP_GATE_* definitions, mirroring the profile-level Kconfig
 * gates:
 *
 *   - full:      NETWORK + PROVISIONING + TLS + SYNC
 *   - no gates:  a core-only image, FILESYSTEM -> CONFIGURATION -> ONLINE
 *   - heartbeat: only HEARTBEAT, FILESYSTEM -> CONFIGURATION -> HEARTBEAT
 *                -> ONLINE and a lost heartbeat returns to SAFE_OFF
 *
 * States and events removed by a disabled gate are not referenced by the
 * corresponding build (the assertions are preprocessor-selected too).
 */

#include "unity.h"

#include "hq_app_state.h"
#include "osal_test_support.h"

static uint32_t s_now_ms;

static uint32_t test_now(void)
{
    return s_now_ms;
}

static hq_app_state_config_t test_config(void)
{
    hq_app_state_config_t config = {0};

    config.now_ms = test_now;
    config.retry_initial_delay_ms = 1000u;
    config.retry_max_delay_ms = 4000u;
    config.retry_max_attempts = 3u;
    config.watchdog_timeout_ms = 60000u;
    return config;
}

static void boot_to_configuration(void)
{
    hq_app_state_config_t config = test_config();

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK, hq_app_state_init(&config));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK, hq_app_state_start());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_FILESYSTEM, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_FS_OK, HQ_APP_OWNER_FILESYSTEM));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_CONFIGURATION,
                          hq_app_state_current());
}

static void assert_online_after_enabled_gates(void)
{
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_CONFIG_OK,
                             HQ_APP_OWNER_CONFIGURATION));

#if HQ_APP_GATE_NETWORK_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_NETWORK, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_NETWORK_CONNECTED,
                             HQ_APP_OWNER_NETWORK));

#if HQ_APP_GATE_TLS_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_TLS, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_TLS_CONNECTED, HQ_APP_OWNER_MQTT));
#if HQ_APP_GATE_SYNC_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SYNC, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_SYNC_COMPLETE,
                             HQ_APP_OWNER_INTEGRATION));
    TEST_ASSERT_EQUAL_INT(HQ_APP_OWNER_INTEGRATION,
                          hq_app_state_last_owner());
#endif
#elif HQ_APP_GATE_SYNC_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SYNC, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_SYNC_COMPLETE,
                             HQ_APP_OWNER_INTEGRATION));
    TEST_ASSERT_EQUAL_INT(HQ_APP_OWNER_INTEGRATION,
                          hq_app_state_last_owner());
#endif
#elif HQ_APP_GATE_TLS_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_TLS, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_TLS_CONNECTED, HQ_APP_OWNER_MQTT));
#if HQ_APP_GATE_SYNC_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SYNC, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_SYNC_COMPLETE,
                             HQ_APP_OWNER_INTEGRATION));
#endif
#elif HQ_APP_GATE_SYNC_ENABLED
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SYNC, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_SYNC_COMPLETE,
                             HQ_APP_OWNER_INTEGRATION));
#elif HQ_APP_HEARTBEAT_PATH_ACTIVE
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_HEARTBEAT, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_HEARTBEAT,
                             HQ_APP_OWNER_HEARTBEAT));
#endif

    TEST_ASSERT_TRUE(hq_app_state_is_online());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_ONLINE, hq_app_state_current());
}

static void test_enabled_gate_chain_reaches_online(void)
{
    boot_to_configuration();
    assert_online_after_enabled_gates();
}

#if HQ_APP_GATE_PROVISIONING_ENABLED
static void test_provisioning_substate_returns_to_network(void)
{
    boot_to_configuration();

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_CONFIG_OK,
                             HQ_APP_OWNER_CONFIGURATION));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_NETWORK, hq_app_state_current());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_PROVISIONING_STARTED,
                             HQ_APP_OWNER_NETWORK));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_PROVISIONING,
                          hq_app_state_current());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_PROVISIONING_SUCCEEDED,
                             HQ_APP_OWNER_NETWORK));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_NETWORK, hq_app_state_current());
}
#endif

#if HQ_APP_GATE_NETWORK_ENABLED
static void test_network_failure_retries_network(void)
{
    boot_to_configuration();

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_CONFIG_OK,
                             HQ_APP_OWNER_CONFIGURATION));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_NETWORK, hq_app_state_current());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_NETWORK_FAILED,
                             HQ_APP_OWNER_NETWORK));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SAFE_OFF, hq_app_state_current());
    TEST_ASSERT_TRUE(hq_app_state_retry_pending());
    TEST_ASSERT_EQUAL_UINT32(1000u, hq_app_state_retry_delay_ms());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK, hq_app_state_poll_at(999u));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SAFE_OFF, hq_app_state_current());
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK, hq_app_state_poll_at(1000u));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_NETWORK, hq_app_state_current());
    TEST_ASSERT_EQUAL_UINT32(1u, hq_app_state_retry_attempts_used());
}
#endif

#if !HQ_APP_GATE_NETWORK_ENABLED && !HQ_APP_GATE_PROVISIONING_ENABLED && \
    !HQ_APP_GATE_TLS_ENABLED && !HQ_APP_GATE_SYNC_ENABLED && \
    !HQ_APP_GATE_HEARTBEAT_ENABLED
static void test_no_gate_reaches_online_directly(void)
{
    boot_to_configuration();

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_CONFIG_OK,
                             HQ_APP_OWNER_CONFIGURATION));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_ONLINE, hq_app_state_current());
    TEST_ASSERT_TRUE(hq_app_state_is_online());
}
#endif

#if HQ_APP_HEARTBEAT_PATH_ACTIVE
static void test_heartbeat_gate_requires_heartbeat_and_fails_off(void)
{
    boot_to_configuration();

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_CONFIG_OK,
                             HQ_APP_OWNER_CONFIGURATION));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_HEARTBEAT, hq_app_state_current());
    TEST_ASSERT_FALSE(hq_app_state_is_online());

    /* Heartbeat itself is accepted from any reporting context. */
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_HEARTBEAT,
                             HQ_APP_OWNER_EXTERNAL));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_ONLINE, hq_app_state_current());
    TEST_ASSERT_TRUE(hq_app_state_is_online());

    /* A periodic heartbeat while online refreshes liveness. */
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_HEARTBEAT,
                             HQ_APP_OWNER_HEARTBEAT));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_ONLINE, hq_app_state_current());

    /* Losing a valid heartbeat fails off and retries the heartbeat gate. */
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_HEARTBEAT_LOST,
                             HQ_APP_OWNER_HEARTBEAT));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SAFE_OFF, hq_app_state_current());
    TEST_ASSERT_TRUE(hq_app_state_retry_pending());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK, hq_app_state_poll_at(1000u));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_HEARTBEAT, hq_app_state_current());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_HEARTBEAT,
                             HQ_APP_OWNER_HEARTBEAT));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_ONLINE, hq_app_state_current());

    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_OK,
        hq_app_state_deliver(HQ_APP_EVENT_HEARTBEAT_LOST,
                             HQ_APP_OWNER_HEARTBEAT));
    TEST_ASSERT_EQUAL_INT(HQ_APP_STATE_SAFE_OFF, hq_app_state_current());
}
#endif

void setUp(void)
{
    osal_test_log_reset();
    s_now_ms = 0u;
}

void tearDown(void)
{
    hq_app_state_deinit();
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_enabled_gate_chain_reaches_online);
#if HQ_APP_GATE_PROVISIONING_ENABLED
    RUN_TEST(test_provisioning_substate_returns_to_network);
#endif
#if HQ_APP_GATE_NETWORK_ENABLED
    RUN_TEST(test_network_failure_retries_network);
#endif
#if !HQ_APP_GATE_NETWORK_ENABLED && !HQ_APP_GATE_PROVISIONING_ENABLED && \
    !HQ_APP_GATE_TLS_ENABLED && !HQ_APP_GATE_SYNC_ENABLED && \
    !HQ_APP_GATE_HEARTBEAT_ENABLED
    RUN_TEST(test_no_gate_reaches_online_directly);
#endif
#if HQ_APP_HEARTBEAT_PATH_ACTIVE
    RUN_TEST(test_heartbeat_gate_requires_heartbeat_and_fails_off);
#endif
    return UNITY_END();
}
