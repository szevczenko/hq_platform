/*
 * hq_homeassistant discovery document tests.
 *
 * The discovery builder is the pure-logic part of the Home Assistant
 * integration: it turns a device and an entity description into the discovery
 * topic and the discovery JSON document Home Assistant consumes. The tests
 * compare the generated document with the reference document of the Home
 * Assistant MQTT discovery format (structurally, with cJSON), so a changed key,
 * a changed topic or a changed default is a test failure and not a surprise in
 * a Home Assistant installation.
 *
 * The module builds strings only, so the suite compiles ha_discovery.c
 * directly and runs in every profile, whatever integration the profile
 * selects.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "ha_discovery.h"

#include "unity.h"

/* ------------------------------------------------------------------------- */
/* Fixtures                                                                  */
/* ------------------------------------------------------------------------- */

static const ha_discovery_device_t k_device = {
	.node_id = "lamp01",
	.device_name = "Lamp",
};

static const ha_discovery_entity_t k_light = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_SWITCH,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
};

/* The same switch with every optional value overridden: Home Assistant's own
 * defaults ("ON"/"OFF", the payload as the command) are replaced explicitly. */
static const ha_discovery_entity_t k_light_override = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_SWITCH,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
	.command_template = "{\"on\": {{ 'true' if value == 'ON' else 'false' }}}",
	.payload_on = "ON",
	.payload_off = "OFF",
	.state_on = "ON",
	.state_off = "OFF",
};

static const ha_discovery_entity_t k_button = {
	.object_id = "button",
	.name = "Button",
	.component = HA_DISCOVERY_COMPONENT_BINARY_SENSOR,
	.value_template = "{{ 'ON' if value_json.button.pressed else 'OFF' }}",
};

static const ha_discovery_entity_t k_uptime = {
	.object_id = "uptime",
	.name = "Uptime",
	.component = HA_DISCOVERY_COMPONENT_SENSOR,
	.value_template = "{{ value_json.uptime_ms }}",
	.unit_of_measurement = "ms",
	.device_class = "duration",
	.state_class = "measurement",
};

/* Reference documents of the Home Assistant MQTT discovery format. Keys whose
 * value is a Home Assistant default (payload_available, payload_not_available,
 * payload_on, payload_off, state_on, state_off) are absent on purpose. */
static const char *const k_light_reference =
	"{"
	"\"name\":\"Light\","
	"\"unique_id\":\"lamp01_light\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"value_template\":\"{{ 'ON' if value_json.light.on else 'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"command_topic\":\"hq/v1/default/lamp01/cmd/set_light\","
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

static const char *const k_light_override_reference =
	"{"
	"\"name\":\"Light\","
	"\"unique_id\":\"lamp01_light\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"value_template\":\"{{ 'ON' if value_json.light.on else 'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"command_topic\":\"hq/v1/default/lamp01/cmd/set_light\","
	"\"command_template\":\"{\\\"on\\\": {{ 'true' if value == 'ON' else "
	"'false' }}}\","
	"\"payload_on\":\"ON\","
	"\"payload_off\":\"OFF\","
	"\"state_on\":\"ON\","
	"\"state_off\":\"OFF\","
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

static const char *const k_button_reference =
	"{"
	"\"name\":\"Button\","
	"\"unique_id\":\"lamp01_button\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"value_template\":\"{{ 'ON' if value_json.button.pressed else "
	"'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

static const char *const k_uptime_reference =
	"{"
	"\"name\":\"Uptime\","
	"\"unique_id\":\"lamp01_uptime\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"value_template\":\"{{ value_json.uptime_ms }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"unit_of_measurement\":\"ms\","
	"\"device_class\":\"duration\","
	"\"state_class\":\"measurement\","
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

/**
 * Compare a generated document with a reference document.
 *
 * Both are parsed, so the comparison is about the document content (keys,
 * values, nesting) and not about key order or whitespace: two producers of the
 * same discovery document must be interchangeable for Home Assistant.
 */
static void assert_json_matches(const char *reference, const char *actual)
{
	cJSON *expected = cJSON_Parse(reference);
	cJSON *produced = cJSON_Parse(actual);

	TEST_ASSERT_NOT_NULL_MESSAGE(expected, "reference document is not JSON");
	TEST_ASSERT_NOT_NULL_MESSAGE(produced, "generated document is not JSON");

	if (cJSON_Compare(expected, produced, true) == 0) {
		char message[512];

		(void)snprintf(message, sizeof(message),
			       "document mismatch\n  expected: %s\n  actual:   %s",
			       reference, actual);
		TEST_FAIL_MESSAGE(message);
	}

	cJSON_Delete(expected);
	cJSON_Delete(produced);
}

/* ------------------------------------------------------------------------- */
/* Topics                                                                    */
/* ------------------------------------------------------------------------- */

static void test_component_names(void)
{
	TEST_ASSERT_EQUAL_STRING("binary_sensor",
				 ha_discovery_component_name(
					 HA_DISCOVERY_COMPONENT_BINARY_SENSOR));
	TEST_ASSERT_EQUAL_STRING(
		"sensor",
		ha_discovery_component_name(HA_DISCOVERY_COMPONENT_SENSOR));
	TEST_ASSERT_EQUAL_STRING(
		"switch",
		ha_discovery_component_name(HA_DISCOVERY_COMPONENT_SWITCH));
	TEST_ASSERT_NULL(
		ha_discovery_component_name((ha_discovery_component_t)42));
}

static void test_state_and_availability_topics(void)
{
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	ha_discovery_device_t device = k_device;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/state", topic);

	TEST_ASSERT_EQUAL_INT(
		HA_DISCOVERY_OK,
		ha_discovery_availability_topic(&device, topic, sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/availability", topic);

	/* The site namespace is part of the contract topic. */
	device.site_id = "kitchen";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/kitchen/lamp01/state", topic);

	/* An empty site id selects the documented default. */
	device.site_id = "";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/state", topic);
}

static void test_command_topic_and_filter(void)
{
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_command_topic(&k_device, "set_light",
							 topic, sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/cmd/set_light", topic);

	TEST_ASSERT_EQUAL_INT(
		HA_DISCOVERY_OK,
		ha_discovery_command_filter(&k_device, topic, sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/cmd/+", topic);

	/* A command name is one topic level: a separator or a wildcard would
	 * address another entity (or a whole subtree) of the broker. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_command_topic(&k_device, "a/b", topic,
							 sizeof(topic)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_command_topic(&k_device, "+", topic,
							 sizeof(topic)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_command_topic(&k_device, "#", topic,
							 sizeof(topic)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_command_topic(&k_device, "", topic,
							 sizeof(topic)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_command_topic(&k_device, NULL, topic,
							 sizeof(topic)));
}

static void test_config_topic_per_component(void)
{
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_config_topic(&k_device, &k_light, topic,
							sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("homeassistant/switch/lamp01/light/config",
				 topic);

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_config_topic(&k_device, &k_button,
							topic, sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING(
		"homeassistant/binary_sensor/lamp01/button/config", topic);

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_config_topic(&k_device, &k_uptime,
							topic, sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("homeassistant/sensor/lamp01/uptime/config",
				 topic);

	/* An object id must not add a topic level. */
	ha_discovery_entity_t broken = k_uptime;

	broken.object_id = "sensor/uptime";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_config_topic(&k_device, &broken, topic,
							sizeof(topic)));

	broken.object_id = "uptime";
	broken.component = (ha_discovery_component_t)7;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_config_topic(&k_device, &broken, topic,
							sizeof(topic)));
}

static void test_topic_buffers_are_bounded(void)
{
	char topic[16];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_BUFFER_TOO_SMALL,
			      ha_discovery_state_topic(&k_device, topic,
						       sizeof(topic)));
	/* A truncated topic would address a different device: it is never
	 * written. */
	TEST_ASSERT_EQUAL_STRING("", topic);

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&k_device, NULL,
						       sizeof(topic)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&k_device, topic, 0));
}

static void test_topic_identity_is_validated(void)
{
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	ha_discovery_device_t device = k_device;

	device.node_id = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));

	device.node_id = "";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));

	device.node_id = "lamp/01";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));

	device.node_id = "lamp+01";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));

	device.node_id = "lamp01";
	device.site_id = "kitchen/1";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(&device, topic,
						       sizeof(topic)));

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_state_topic(NULL, topic,
						       sizeof(topic)));
}

/* ------------------------------------------------------------------------- */
/* Discovery documents                                                       */
/* ------------------------------------------------------------------------- */

static void test_switch_payload_matches_reference(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_light, payload,
						   sizeof(payload)));
	assert_json_matches(k_light_reference, payload);
}

static void test_switch_payload_with_overrides_matches_reference(void)
{
	/* The overriding description is larger than the canonical one; the
	 * builder accepts any destination size, the transport limit is a property
	 * of the publisher (see test_payload_fits_the_transport_limit). */
	char payload[1024];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_light_override,
						   payload, sizeof(payload)));
	assert_json_matches(k_light_override_reference, payload);
}

static void test_binary_sensor_payload_matches_reference(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_button, payload,
						   sizeof(payload)));
	assert_json_matches(k_button_reference, payload);
}

static void test_sensor_payload_matches_reference(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_uptime, payload,
						   sizeof(payload)));
	assert_json_matches(k_uptime_reference, payload);
}

static void test_payload_carries_the_device_block(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_device_t device = {
		.node_id = "lamp01",
		.device_name = "Kitchen lamp",
		.site_id = "kitchen",
		.manufacturer = "ACME",
		.model = "Lamp-1",
		.sw_version = "1.2.3",
	};
	cJSON *document;
	cJSON *device_block;
	cJSON *identifiers;
	cJSON *member;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &k_button, payload,
						   sizeof(payload)));

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);

	member = cJSON_GetObjectItemCaseSensitive(document, "state_topic");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("hq/v1/kitchen/lamp01/state",
				 member->valuestring);

	device_block = cJSON_GetObjectItemCaseSensitive(document, "device");
	TEST_ASSERT_TRUE(cJSON_IsObject(device_block));

	identifiers = cJSON_GetObjectItemCaseSensitive(device_block,
						      "identifiers");
	TEST_ASSERT_TRUE(cJSON_IsArray(identifiers));
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(identifiers));
	TEST_ASSERT_EQUAL_STRING(
		"lamp01",
		cJSON_GetArrayItem(identifiers, 0)->valuestring);

	TEST_ASSERT_EQUAL_STRING(
		"Kitchen lamp",
		cJSON_GetObjectItemCaseSensitive(device_block, "name")
			->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"ACME",
		cJSON_GetObjectItemCaseSensitive(device_block, "manufacturer")
			->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"Lamp-1",
		cJSON_GetObjectItemCaseSensitive(device_block, "model")
			->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"1.2.3",
		cJSON_GetObjectItemCaseSensitive(device_block, "sw_version")
			->valuestring);

	cJSON_Delete(document);
}

static void test_payload_omits_absent_optional_members(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	cJSON *document;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_button, payload,
						   sizeof(payload)));

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);

	/* A sensor-only key must not appear on a binary sensor, and an empty
	 * optional value must be absent instead of empty. */
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "command_topic"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document,
							 "unit_of_measurement"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "state_class"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(document, "device"),
		"sw_version"));

	cJSON_Delete(document);
}

static void test_payload_escapes_values(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_device_t device = {
		.node_id = "lamp01",
		.device_name = "Lamp \"quoted\" \\ name",
	};
	ha_discovery_entity_t entity = k_uptime;
	cJSON *document;

	entity.name = "Up\\time";

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &entity, payload,
						   sizeof(payload)));

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_EQUAL_STRING(
		"Lamp \"quoted\" \\ name",
		cJSON_GetObjectItemCaseSensitive(
			cJSON_GetObjectItemCaseSensitive(document, "device"),
			"name")
			->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"Up\\time",
		cJSON_GetObjectItemCaseSensitive(document, "name")->valuestring);

	cJSON_Delete(document);
}

static void test_payload_rejects_invalid_descriptions(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity;
	ha_discovery_device_t device = k_device;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(NULL, &k_button, payload,
						   sizeof(payload)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, NULL, payload,
						   sizeof(payload)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &k_button, NULL,
						   sizeof(payload)));
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &k_button, payload,
						   0));

	/* A device without a name has nothing to show in Home Assistant. */
	device.device_name = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&device, &k_button, payload,
						   sizeof(payload)));

	/* The state topic contract requires a node id. */
	device = k_device;
	device.node_id = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&device, &k_button, payload,
						   sizeof(payload)));

	/* The value is extracted from the state document: without a template
	 * Home Assistant would show the whole document. */
	entity = k_button;
	entity.value_template = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_button;
	entity.name = "";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	/* A switch without a command cannot be operated. */
	entity = k_light;
	entity.command = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_light;
	entity.object_id = "light/on";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_light;
	entity.component = (ha_discovery_component_t)9;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
}

static void test_payload_buffer_is_bounded(void)
{
	char payload[64];

	memset(payload, 'x', sizeof(payload));

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_BUFFER_TOO_SMALL,
			      ha_discovery_payload(&k_device, &k_light, payload,
						   sizeof(payload)));
	TEST_ASSERT_EQUAL_STRING("", payload);
}

static void test_payload_defaults_can_be_overridden(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity = k_button;
	cJSON *document;

	/* An unset value is left out: Home Assistant applies its own default. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "payload_on"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "payload_off"));
	cJSON_Delete(document);

	/* An explicit value replaces the default. */
	entity.payload_on = "1";
	entity.payload_off = "0";

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_EQUAL_STRING(
		"1", cJSON_GetObjectItemCaseSensitive(document, "payload_on")
			     ->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"0", cJSON_GetObjectItemCaseSensitive(document, "payload_off")
			     ->valuestring);
	cJSON_Delete(document);

	/* An empty value is absent, not empty: Home Assistant must not compare
	 * the rendered state against an empty string. */
	entity.payload_on = "";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "payload_on"));
	cJSON_Delete(document);
}

static void test_payload_fits_the_transport_limit(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_device_t device = {
		.node_id = "smart_home_ha",
		.device_name = "Smart Home HA",
	};

	/* The whole document must fit one MQTT message of the platform client,
	 * otherwise it could never be published. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &k_light, payload,
						   sizeof(payload)));
	TEST_ASSERT_TRUE(strlen(payload) + 1u < 512u);
}

/* ------------------------------------------------------------------------- */
/* Runner                                                                    */
/* ------------------------------------------------------------------------- */

void setUp(void)
{
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_component_names);
	RUN_TEST(test_state_and_availability_topics);
	RUN_TEST(test_command_topic_and_filter);
	RUN_TEST(test_config_topic_per_component);
	RUN_TEST(test_topic_buffers_are_bounded);
	RUN_TEST(test_topic_identity_is_validated);
	RUN_TEST(test_switch_payload_matches_reference);
	RUN_TEST(test_switch_payload_with_overrides_matches_reference);
	RUN_TEST(test_binary_sensor_payload_matches_reference);
	RUN_TEST(test_sensor_payload_matches_reference);
	RUN_TEST(test_payload_carries_the_device_block);
	RUN_TEST(test_payload_omits_absent_optional_members);
	RUN_TEST(test_payload_escapes_values);
	RUN_TEST(test_payload_rejects_invalid_descriptions);
	RUN_TEST(test_payload_buffer_is_bounded);
	RUN_TEST(test_payload_defaults_can_be_overridden);
	RUN_TEST(test_payload_fits_the_transport_limit);
	return UNITY_END();
}
