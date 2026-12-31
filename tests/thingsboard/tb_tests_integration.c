/**
 *******************************************************************************
 * @file    tb_tests_integration.c
 * @brief   ThingsBoard implementation of the hq_integration.h contract
 *
 * The tests drive the integration-neutral API against the ThingsBoard client
 * on top of the MQTT mock: configuration validation, connection status, state
 * publication, command subscription/dispatch/removal and deinitialization.
 *******************************************************************************
 */

#include "tb_test_common.h"

#include "hq_integration.h"

#define TEST_ENDPOINT "mqtt://localhost:1883"
#define TEST_ID "tb-integration-test"
#define TEST_TOKEN "integration-token"

static int s_command_calls;
static char s_last_command[64];
static char s_last_payload[128];
static uint32_t s_last_request_id;

static hq_integration_command_result_t
test_command_handler(const hq_integration_command_t *command,
		     char *response_json, size_t response_size, void *user_data)
{
	(void)user_data;

	s_command_calls++;
	s_last_request_id = command->request_id;
	(void)snprintf(s_last_command, sizeof(s_last_command), "%s",
		       command->name);
	(void)snprintf(s_last_payload, sizeof(s_last_payload), "%s",
		       command->payload_json);
	(void)snprintf(response_json, response_size, "{\"handled\":\"%s\"}",
		       command->name);

	return HQ_INTEGRATION_COMMAND_ACCEPTED;
}

static hq_integration_config_t test_config(void)
{
	hq_integration_config_t config;

	memset(&config, 0, sizeof(config));
	config.endpoint = TEST_ENDPOINT;
	config.integration_id = TEST_ID;
	config.credential = TEST_TOKEN;
	config.device_name = "TB integration test";
	return config;
}

/* Every test starts from a clean integration and mock state, and restores it
 * afterwards so a failed assertion cannot leak into the next test. */
static void reset_test_environment(void)
{
	hq_integration_deinit();
	mqtt_app_mock_reset();
	s_command_calls = 0;
	s_last_command[0] = '\0';
	s_last_payload[0] = '\0';
	s_last_request_id = 0;
}

static void init_test_integration(void)
{
	hq_integration_config_t config = test_config();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
}

static void test_init_rejects_missing_configuration(void)
{
	hq_integration_config_t config;

	memset(&config, 0, sizeof(config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.endpoint = TEST_ENDPOINT;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.endpoint = "";
	config.integration_id = TEST_ID;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));
}

static void test_init_rejects_overlong_strings(void)
{
	char overlong[HQ_INTEGRATION_ENDPOINT_MAX_LEN + 2u];
	hq_integration_config_t config = test_config();
	hq_integration_status_t status;

	memset(overlong, 'a', sizeof(overlong) - 1u);
	overlong[sizeof(overlong) - 1u] = '\0';
	config.endpoint = overlong;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
}

static void test_init_connects_and_reports_ready(void)
{
	hq_integration_status_t status;
	hq_integration_config_t config = test_config();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_TRUE(status.initialized);
	TEST_ASSERT_FALSE(status.command_handler_set);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status.connection);
	TEST_ASSERT_EQUAL_INT(0, status.last_error);
}

static void test_init_twice_is_rejected(void)
{
	hq_integration_config_t config = test_config();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_ALREADY_INITIALIZED,
			      hq_integration_init(&config));
}

static void test_publish_state_requires_init(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_publish_state("{}"));
}

static void test_publish_state_rejects_null_document(void)
{
	init_test_integration();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_state(NULL));
}

static void test_publish_state_uses_the_device_telemetry_channel(void)
{
	const char *state = "{\"on\":true,\"level\":42}";
	hq_integration_status_t status;
	int index;

	init_test_integration();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(state));

	index = find_last_publish_on_topic("v1/devices/me/telemetry");
	TEST_ASSERT_TRUE(index >= 0);
	TEST_ASSERT_EQUAL_STRING(state, mock_publishes[index].message);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_EQUAL_UINT32(1u, status.published_states);
}

static void test_publish_state_requires_a_connected_transport(void)
{
	hq_integration_status_t status;

	init_test_integration();
	mqtt_app_mock_simulate_remote_disconnect();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      hq_integration_publish_state("{\"on\":false}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_CONNECTING,
			      status.connection);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      status.last_error);
}

static void test_on_command_requires_init(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_on_command(test_command_handler,
							NULL));
}

static void test_on_command_subscribes_and_dispatches(void)
{
	const char *request =
		"{\"method\":\"setRgb\",\"params\":{\"rgb\":\"FF0000\"}}";
	hq_integration_status_t status;
	int response_index;

	init_test_integration();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(test_command_handler,
							NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_TRUE(status.command_handler_set);

	mqtt_app_mock_deliver_message("v1/devices/me/rpc/request/42", request,
				      strlen(request));

	TEST_ASSERT_EQUAL_INT(1, s_command_calls);
	TEST_ASSERT_EQUAL_STRING("setRgb", s_last_command);
	TEST_ASSERT_EQUAL_STRING("{\"rgb\":\"FF0000\"}", s_last_payload);
	TEST_ASSERT_EQUAL_UINT32(42u, s_last_request_id);

	response_index =
		find_last_publish_on_topic("v1/devices/me/rpc/response/42");
	TEST_ASSERT_TRUE(response_index >= 0);
	TEST_ASSERT_EQUAL_STRING("{\"handled\":\"setRgb\"}",
				 mock_publishes[response_index].message);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_EQUAL_UINT32(1u, status.received_commands);
}

static void test_removing_the_handler_stops_dispatch(void)
{
	const char *request = "{\"method\":\"setRgb\",\"params\":{}}";
	hq_integration_status_t status;

	init_test_integration();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(test_command_handler,
							NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(NULL, NULL));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.command_handler_set);

	mqtt_app_mock_deliver_message("v1/devices/me/rpc/request/7", request,
				      strlen(request));
	TEST_ASSERT_EQUAL_INT(0, s_command_calls);
}

static void test_deinit_resets_the_integration(void)
{
	hq_integration_status_t status;

	init_test_integration();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state("{\"on\":true}"));
	hq_integration_deinit();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);
	TEST_ASSERT_EQUAL_INT(0u, status.published_states);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_publish_state("{}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_on_command(test_command_handler,
							NULL));
}

static void test_status_rejects_null_output(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_status(NULL));
}

static void test_status_before_init_is_offline(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);
}

static void tb_record_heartbeat(uint64_t ts_ms, uint32_t seq, void *user_data)
{
	(void)ts_ms;
	(void)seq;
	(void)user_data;
}

static void test_events_and_controller_heartbeat_are_unsupported(void)
{
	init_test_integration();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_UNSUPPORTED,
			      hq_integration_publish_event("light", "state_changed",
							   "{}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_UNSUPPORTED,
		hq_integration_publish_child_event("node_a", "lock", "unlocked",
						   "{}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_UNSUPPORTED,
		hq_integration_on_controller_heartbeat(tb_record_heartbeat, NULL));
}

void run_integration_tests(void)
{
	reset_test_environment();
	RUN_TEST(test_init_rejects_missing_configuration);
	reset_test_environment();
	RUN_TEST(test_init_rejects_overlong_strings);
	reset_test_environment();
	RUN_TEST(test_init_connects_and_reports_ready);
	reset_test_environment();
	RUN_TEST(test_init_twice_is_rejected);
	reset_test_environment();
	RUN_TEST(test_publish_state_requires_init);
	reset_test_environment();
	RUN_TEST(test_publish_state_rejects_null_document);
	reset_test_environment();
	RUN_TEST(test_publish_state_uses_the_device_telemetry_channel);
	reset_test_environment();
	RUN_TEST(test_publish_state_requires_a_connected_transport);
	reset_test_environment();
	RUN_TEST(test_on_command_requires_init);
	reset_test_environment();
	RUN_TEST(test_on_command_subscribes_and_dispatches);
	reset_test_environment();
	RUN_TEST(test_removing_the_handler_stops_dispatch);
	reset_test_environment();
	RUN_TEST(test_deinit_resets_the_integration);
	reset_test_environment();
	RUN_TEST(test_status_rejects_null_output);
	reset_test_environment();
	RUN_TEST(test_status_before_init_is_offline);
	reset_test_environment();
	RUN_TEST(test_events_and_controller_heartbeat_are_unsupported);
	reset_test_environment();
}
