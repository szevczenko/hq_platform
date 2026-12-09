/*
 * hq_homeassistant integration tests.
 *
 * The suite drives the integration contract (hq_integration.h) implemented by
 * ha_integration.c against the mqtt_app.h double of the test tree, so the
 * behaviour of the Home Assistant integration is verified without a broker:
 *
 *   - init validates the configuration and the endpoint scheme,
 *   - init publishes one discovery document per entity of the platform entity
 *     set plus the `online` availability message,
 *   - publish_state uses the contract state topic,
 *   - the command subscription uses hq/v1/<site>/<id>/cmd/+ and answers on
 *     hq/v1/<site>/<id>/cmd/<name>/res,
 *   - deinit publishes `offline` and releases the transport.
 *
 * The discovery wire format itself is covered by ha_discovery_test.c.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "hq_integration.h"
#include "mqtt_app_mock.h"

#include "unity.h"

/* ------------------------------------------------------------------------- */
/* Fixtures and helpers                                                       */
/* ------------------------------------------------------------------------- */

#define HA_NODE_ID "lamp01"
#define HA_STATE_TOPIC "hq/v1/default/lamp01/state"
#define HA_AVAILABILITY_TOPIC "hq/v1/default/lamp01/availability"
#define HA_COMMAND_FILTER "hq/v1/default/lamp01/cmd/+"

static const hq_integration_config_t k_config = {
	.endpoint = "mqtt://broker.local:1883",
	.integration_id = HA_NODE_ID,
	.credential = "secret",
	.device_name = "Lamp",
};

/** Records the commands the integration delivers. */
typedef struct {
	unsigned calls;
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1u];
	char payload[256];
	uint32_t request_id;
	hq_integration_command_result_t result;
	const char *response;
} command_recorder_t;

static command_recorder_t s_recorder;

static hq_integration_command_result_t
record_command(const hq_integration_command_t *command, char *response_json,
	       size_t response_size, void *user_data)
{
	command_recorder_t *recorder = user_data;

	recorder->calls++;
	(void)snprintf(recorder->name, sizeof(recorder->name), "%s",
		       command->name);
	(void)snprintf(recorder->payload, sizeof(recorder->payload), "%s",
		       command->payload_json);
	recorder->request_id = command->request_id;

	if (recorder->result != HQ_INTEGRATION_COMMAND_UNHANDLED &&
	    recorder->response != NULL) {
		(void)snprintf(response_json, response_size, "%s",
			       recorder->response);
	}

	return recorder->result;
}

/** Index of the first publication on @p topic, or -1. */
static int find_publish(const char *topic, int start)
{
	for (int index = start; index < mock_publish_count; index++) {
		if (strcmp(mock_publishes[index].topic, topic) == 0) {
			return index;
		}
	}

	return -1;
}

static int count_publishes_on(const char *topic)
{
	int count = 0;

	for (int index = find_publish(topic, 0); index >= 0;
	     index = find_publish(topic, index + 1)) {
		count++;
	}

	return count;
}

static void assert_publish_is_json(const char *topic)
{
	int index = find_publish(topic, 0);
	cJSON *document;

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index, topic);
	document = cJSON_Parse(mock_publishes[index].message);
	TEST_ASSERT_NOT_NULL_MESSAGE(document, mock_publishes[index].message);
	cJSON_Delete(document);
}

static bool init_integration(void)
{
	return hq_integration_init(&k_config) == HQ_INTEGRATION_OK;
}

/* ------------------------------------------------------------------------- */
/* init                                                                      */
/* ------------------------------------------------------------------------- */

static void test_init_rejects_an_incomplete_configuration(void)
{
	hq_integration_config_t config;
	hq_integration_status_t status;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(NULL));

	config = k_config;
	config.endpoint = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.endpoint = "";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.integration_id = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.integration_id = "";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* A rejected init must not leave the integration initialized. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);
}

static void test_init_rejects_an_unsupported_endpoint(void)
{
	hq_integration_config_t config = k_config;

	/* A ThingsBoard HTTP endpoint is not a broker URI of this integration. */
	config.endpoint = "https://thingsboard.local";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.endpoint = "broker.local:1883";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.endpoint = "mqtts://broker.local:8883";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
}

static void test_init_publishes_discovery_for_the_entity_set(void)
{
	TEST_ASSERT_TRUE(init_integration());

	/* One document per entity of the platform entity set, on the discovery
	 * topic Home Assistant subscribes to. */
	assert_publish_is_json("homeassistant/switch/lamp01/light/config");
	assert_publish_is_json("homeassistant/sensor/lamp01/uptime/config");
	assert_publish_is_json(
		"homeassistant/binary_sensor/lamp01/online/config");

	/* The device becomes available together with its description. */
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(HA_AVAILABILITY_TOPIC));
	TEST_ASSERT_EQUAL_STRING(
		"online", mock_publishes[find_publish(HA_AVAILABILITY_TOPIC, 0)]
				  .message);
}

static void test_discovery_document_describes_the_contract_topics(void)
{
	int index;
	cJSON *document;
	cJSON *member;

	TEST_ASSERT_TRUE(init_integration());

	index = find_publish("homeassistant/switch/lamp01/light/config", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);

	document = cJSON_Parse(mock_publishes[index].message);
	TEST_ASSERT_NOT_NULL(document);

	member = cJSON_GetObjectItemCaseSensitive(document, "state_topic");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING(HA_STATE_TOPIC, member->valuestring);

	member = cJSON_GetObjectItemCaseSensitive(document, "availability_topic");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING(HA_AVAILABILITY_TOPIC, member->valuestring);

	/* The writable entity is operated on the contract command topic. */
	member = cJSON_GetObjectItemCaseSensitive(document, "command_topic");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/cmd/set_light",
				 member->valuestring);

	member = cJSON_GetObjectItemCaseSensitive(document, "unique_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("lamp01_light", member->valuestring);

	cJSON_Delete(document);
}

static void test_status_is_ready_once_discovery_is_published(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));

	TEST_ASSERT_TRUE(status.initialized);
	TEST_ASSERT_FALSE(status.command_handler_set);
	TEST_ASSERT_EQUAL_INT(0, status.last_error);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status.connection);

	/* Losing the transport returns the integration to CONNECTING. */
	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_CONNECTING,
			      status.connection);
}

static void test_reconnect_republishes_the_discovery(void)
{
	int discovery_before;

	TEST_ASSERT_TRUE(init_integration());
	discovery_before =
		count_publishes_on("homeassistant/switch/lamp01/light/config");
	TEST_ASSERT_EQUAL_INT(1, discovery_before);

	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();

	/* A new broker session must be described again: discovery documents are
	 * the only thing Home Assistant knows about the device. */
	TEST_ASSERT_EQUAL_INT(
		2, count_publishes_on("homeassistant/switch/lamp01/light/config"));
	TEST_ASSERT_EQUAL_INT(2, count_publishes_on(HA_AVAILABILITY_TOPIC));
}

static void test_init_twice_is_rejected(void)
{
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_ALREADY_INITIALIZED,
			      hq_integration_init(&k_config));
}

static void test_site_id_namespaces_the_topics(void)
{
	hq_integration_config_t config = k_config;

	config.site_id = "kitchen";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	assert_publish_is_json("homeassistant/switch/lamp01/light/config");
	TEST_ASSERT_EQUAL_INT(
		1, count_publishes_on("hq/v1/kitchen/lamp01/availability"));

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_state("{\"state\":\"online\"}"));
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on("hq/v1/kitchen/lamp01/state"));
}

/* ------------------------------------------------------------------------- */
/* publish_state                                                             */
/* ------------------------------------------------------------------------- */

static void test_publish_state_uses_the_contract_topic(void)
{
	hq_integration_status_t status;
	int index;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_state("{\"state\":\"online\"}"));

	index = find_publish(HA_STATE_TOPIC, 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_EQUAL_STRING("{\"state\":\"online\"}",
				 mock_publishes[index].message);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[index].qos);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_EQUAL_INT(1, status.published_states);
	TEST_ASSERT_EQUAL_INT(0, status.last_error);
}

static void test_publish_state_rejects_invalid_calls(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_publish_state("{}"));

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_state(NULL));
}

static void test_publish_state_requires_a_connection(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	mqtt_app_mock_simulate_remote_disconnect();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      hq_integration_publish_state("{}"));
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(HA_STATE_TOPIC));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      status.last_error);
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

static void test_on_command_requires_initialization(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_on_command(record_command, &s_recorder));
}

static void test_command_subscription_and_result(void)
{
	hq_integration_status_t status;
	int result_index;

	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = "{\"ok\":true}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	/* One subscription covers every command of the device. */
	TEST_ASSERT_EQUAL_INT(1, mock_subscribe_count);
	TEST_ASSERT_EQUAL_STRING(HA_COMMAND_FILTER, mock_subscribes[0].topic);

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light",
				      "{\"on\":true}", strlen("{\"on\":true}"));

	TEST_ASSERT_EQUAL_INT(1, s_recorder.calls);
	TEST_ASSERT_EQUAL_STRING("set_light", s_recorder.name);
	TEST_ASSERT_EQUAL_STRING("{\"on\":true}", s_recorder.payload);
	TEST_ASSERT_EQUAL_INT(0, s_recorder.request_id);

	/* The response of the handler is published as the command result. */
	result_index =
		find_publish("hq/v1/default/lamp01/cmd/set_light/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);
	TEST_ASSERT_EQUAL_STRING("{\"ok\":true}",
				 mock_publishes[result_index].message);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_TRUE(status.command_handler_set);
	TEST_ASSERT_EQUAL_INT(1, status.received_commands);
}

static void test_command_default_response_of_an_accepted_command(void)
{
	int result_index;

	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/ping", "", 0);

	result_index = find_publish("hq/v1/default/lamp01/cmd/ping/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);
	TEST_ASSERT_EQUAL_STRING("{\"ok\":true}",
				 mock_publishes[result_index].message);

	/* An empty command carries the empty JSON object of the contract. */
	TEST_ASSERT_EQUAL_STRING("{}", s_recorder.payload);
}

static void test_command_with_a_raw_payload_is_wrapped(void)
{
	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light", "ON",
				      strlen("ON"));

	/* hq_integration_command_t always carries a JSON object. */
	TEST_ASSERT_EQUAL_STRING("{\"payload\":\"ON\"}", s_recorder.payload);
}

static void test_unhandled_command_produces_no_result(void)
{
	int publishes_before;

	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_UNHANDLED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	publishes_before = mock_publish_count;
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/unknown", "{}",
				      strlen("{}"));

	TEST_ASSERT_EQUAL_INT(1, s_recorder.calls);
	TEST_ASSERT_EQUAL_INT(publishes_before, mock_publish_count);
}

static void test_rejected_command_reports_the_reason(void)
{
	int result_index;

	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_REJECTED;
	s_recorder.response = "{\"error\":\"unsupported\"}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light",
				      "{\"on\":true}", strlen("{\"on\":true}"));

	result_index =
		find_publish("hq/v1/default/lamp01/cmd/set_light/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);
	TEST_ASSERT_EQUAL_STRING("{\"error\":\"unsupported\"}",
				 mock_publishes[result_index].message);
}

static void test_unregistering_the_handler_stops_delivery(void)
{
	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(NULL, NULL));

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light", "{}",
				      strlen("{}"));

	TEST_ASSERT_EQUAL_INT(0, s_recorder.calls);
}

static void test_command_name_from_another_device_is_ignored(void)
{
	TEST_ASSERT_TRUE(init_integration());

	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	/* The mock delivers to the registered filter only, so the call proves
	 * the filter does not match a foreign namespace. */
	mqtt_app_mock_deliver_message("hq/v1/default/other/cmd/set_light", "{}",
				      strlen("{}"));

	TEST_ASSERT_EQUAL_INT(0, s_recorder.calls);
}

/* ------------------------------------------------------------------------- */
/* deinit                                                                    */
/* ------------------------------------------------------------------------- */

static void test_deinit_publishes_offline_and_releases_the_transport(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_command(record_command, &s_recorder));

	hq_integration_deinit();

	TEST_ASSERT_EQUAL_STRING(
		"offline", mock_publishes[mock_publish_count - 1].message);
	TEST_ASSERT_EQUAL_STRING(HA_AVAILABILITY_TOPIC,
				 mock_publishes[mock_publish_count - 1].topic);
	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_FALSE(status.command_handler_set);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);

	/* Every other call reports the missing initialization. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_publish_state("{}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_on_command(record_command,
							&s_recorder));
}

static void test_deinit_is_idempotent(void)
{
	TEST_ASSERT_TRUE(init_integration());
	hq_integration_deinit();
	hq_integration_deinit();

	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);
}

static void test_reinit_after_deinit_starts_a_new_session(void)
{
	int discovery_before;

	TEST_ASSERT_TRUE(init_integration());
	discovery_before =
		count_publishes_on("homeassistant/switch/lamp01/light/config");
	hq_integration_deinit();

	TEST_ASSERT_TRUE(init_integration());
	/* The new session describes the device again. */
	TEST_ASSERT_EQUAL_INT(
		discovery_before + 1,
		count_publishes_on("homeassistant/switch/lamp01/light/config"));
}

/* ------------------------------------------------------------------------- */
/* Broker last will (the unclean half of the availability contract)          */
/* ------------------------------------------------------------------------- */

static void test_init_registers_the_availability_will(void)
{
	TEST_ASSERT_TRUE(init_integration());

	TEST_ASSERT_TRUE_MESSAGE(mock_will.active,
				 "hq_integration_init() registered a will");
	TEST_ASSERT_EQUAL_STRING(HA_AVAILABILITY_TOPIC, mock_will.topic);
	TEST_ASSERT_EQUAL_STRING("offline", mock_will.payload);
	/* The QoS of every other availability publication of the integration. */
	TEST_ASSERT_EQUAL_INT(1, mock_will.qos);
	/* An availability topic is only useful retained. */
	TEST_ASSERT_TRUE(mock_will.retain);

	/* A will is a CONNECT property, so it must already be registered when the
	 * session starts: the snapshot taken by mqtt_app_init() carries it. */
	TEST_ASSERT_TRUE(mock_will_at_init.active);
	TEST_ASSERT_EQUAL_STRING(HA_AVAILABILITY_TOPIC,
				 mock_will_at_init.topic);
	TEST_ASSERT_EQUAL_STRING("offline", mock_will_at_init.payload);
	TEST_ASSERT_EQUAL_INT(1, mock_will_at_init.qos);
	TEST_ASSERT_TRUE(mock_will_at_init.retain);
}

static void test_will_matches_the_discovery_availability_configuration(void)
{
	cJSON *document;
	cJSON *availability;
	cJSON *not_available;
	const char *advertised_offline;
	int index;

	TEST_ASSERT_TRUE(init_integration());

	index = find_publish("homeassistant/switch/lamp01/light/config", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);

	document = cJSON_Parse(mock_publishes[index].message);
	TEST_ASSERT_NOT_NULL(document);

	/* Home Assistant reads the availability from this topic, so the will must
	 * carry exactly the topic the discovery document advertises. */
	availability = cJSON_GetObjectItemCaseSensitive(document,
							"availability_topic");
	TEST_ASSERT_TRUE(cJSON_IsString(availability));
	TEST_ASSERT_EQUAL_STRING(availability->valuestring, mock_will.topic);

	/* ... and the payload the document declares for "not available". The key
	 * is omitted when it is Home Assistant's own default. */
	not_available = cJSON_GetObjectItemCaseSensitive(
		document, "payload_not_available");
	advertised_offline = cJSON_IsString(not_available) ?
				     not_available->valuestring :
				     "offline";
	TEST_ASSERT_EQUAL_STRING(advertised_offline, mock_will.payload);

	cJSON_Delete(document);
}

static void test_deinit_publishes_offline_itself_and_clears_the_will(void)
{
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_TRUE(mock_will.active);

	hq_integration_deinit();

	/* The clean half of the contract is unchanged: the shutdown publishes
	 * `offline` itself, because the DISCONNECT it sends suppresses the will. */
	TEST_ASSERT_TRUE(mock_publish_count > 0);
	TEST_ASSERT_EQUAL_STRING(HA_AVAILABILITY_TOPIC,
				 mock_publishes[mock_publish_count - 1].topic);
	TEST_ASSERT_EQUAL_STRING(
		"offline", mock_publishes[mock_publish_count - 1].message);

	/* The will is consumer-owned state that outlives mqtt_app_deinit(), so the
	 * integration clears it: a later session must not inherit it. */
	TEST_ASSERT_EQUAL_INT(1, mock_will_clear_count);
	TEST_ASSERT_FALSE(mock_will.active);
	TEST_ASSERT_EQUAL_STRING("", mock_will.topic);
}

/* ------------------------------------------------------------------------- */
/* Runner                                                                    */
/* ------------------------------------------------------------------------- */

void setUp(void)
{
	mqtt_app_mock_reset();
	memset(&s_recorder, 0, sizeof(s_recorder));
}

void tearDown(void)
{
	hq_integration_deinit();
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_init_rejects_an_incomplete_configuration);
	RUN_TEST(test_init_rejects_an_unsupported_endpoint);
	RUN_TEST(test_init_publishes_discovery_for_the_entity_set);
	RUN_TEST(test_discovery_document_describes_the_contract_topics);
	RUN_TEST(test_status_is_ready_once_discovery_is_published);
	RUN_TEST(test_reconnect_republishes_the_discovery);
	RUN_TEST(test_init_twice_is_rejected);
	RUN_TEST(test_site_id_namespaces_the_topics);
	RUN_TEST(test_publish_state_uses_the_contract_topic);
	RUN_TEST(test_publish_state_rejects_invalid_calls);
	RUN_TEST(test_publish_state_requires_a_connection);
	RUN_TEST(test_on_command_requires_initialization);
	RUN_TEST(test_command_subscription_and_result);
	RUN_TEST(test_command_default_response_of_an_accepted_command);
	RUN_TEST(test_command_with_a_raw_payload_is_wrapped);
	RUN_TEST(test_unhandled_command_produces_no_result);
	RUN_TEST(test_rejected_command_reports_the_reason);
	RUN_TEST(test_unregistering_the_handler_stops_delivery);
	RUN_TEST(test_command_name_from_another_device_is_ignored);
	RUN_TEST(test_deinit_publishes_offline_and_releases_the_transport);
	RUN_TEST(test_deinit_is_idempotent);
	RUN_TEST(test_reinit_after_deinit_starts_a_new_session);
	RUN_TEST(test_init_registers_the_availability_will);
	RUN_TEST(test_will_matches_the_discovery_availability_configuration);
	RUN_TEST(test_deinit_publishes_offline_itself_and_clears_the_will);
	return UNITY_END();
}
