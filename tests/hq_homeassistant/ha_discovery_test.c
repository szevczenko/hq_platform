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

/* Longest device identity the integration contract accepts
 * (HQ_INTEGRATION_ID_MAX_LEN / HQ_INTEGRATION_NAME_MAX_LEN in hq_integration.h,
 * both 64). Repeated here so the pure-logic suite stays independent of the
 * integration headers; a divergence would only make the bound test stricter. */
#define HA_TEST_ID_MAX_LEN 64u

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
	.command_template =
		"{\"on\": {{ 'true' if value == 'ON' else 'false' }}}",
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

/* A dimmable light in Home Assistant's default schema: the state and the
 * brightness are two templates over the same state document, and both commands
 * stay in the cmd/<name> namespace. */
static const ha_discovery_entity_t k_dimmable_light = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_LIGHT,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
	.brightness_value_template = "{{ value_json.light.brightness }}",
	.brightness_command = "set_brightness",
	.brightness_command_template = "{\"brightness\": {{ value }}}",
	.on_command_type = "brightness",
	.brightness_scale = 100,
};

/* The leanest dimmable light: only the brightness pair, so Home Assistant's own
 * on_command_type ("last") and brightness_scale (255) defaults apply and stay
 * out of the document. */
static const ha_discovery_entity_t k_dimmable_light_defaults = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_LIGHT,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
	.brightness_value_template = "{{ value_json.light.brightness }}",
	.brightness_command = "set_brightness",
};

/* A light without the brightness pair is a valid on/off light. */
static const ha_discovery_entity_t k_on_off_light = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_LIGHT,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
};

/* The RGB light of the platform entity set: the brightness pair plus the RGB
 * pair, all four templates over the one state document. */
static const ha_discovery_entity_t k_rgb_light = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_LIGHT,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
	.brightness_value_template = "{{ value_json.light.brightness }}",
	.brightness_command = "set_brightness",
	.brightness_command_template = "{\"brightness\": {{ value }}}",
	.brightness_scale = 100,
	.rgb_value_template = "{{ value_json.light.rgb | join(',') }}",
	.rgb_command = "set_color",
	.rgb_command_template =
		"{\"red\": {{ red }}, \"green\": {{ green }}, \"blue\": {{ blue }}}",
};

static const char *const k_rgb_light_reference =
	"{"
	"\"name\":\"Light\","
	"\"unique_id\":\"lamp01_light\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"state_value_template\":\"{{ 'ON' if value_json.light.on else 'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"command_topic\":\"hq/v1/default/lamp01/cmd/set_light\","
	"\"brightness_state_topic\":\"hq/v1/default/lamp01/state\","
	"\"brightness_value_template\":\"{{ value_json.light.brightness }}\","
	"\"brightness_command_topic\":\"hq/v1/default/lamp01/cmd/set_brightness\","
	"\"brightness_command_template\":\"{\\\"brightness\\\": {{ value }}}\","
	"\"brightness_scale\":100,"
	"\"rgb_state_topic\":\"hq/v1/default/lamp01/state\","
	"\"rgb_value_template\":\"{{ value_json.light.rgb | join(',') }}\","
	"\"rgb_command_topic\":\"hq/v1/default/lamp01/cmd/set_color\","
	"\"rgb_command_template\":\"{\\\"red\\\": {{ red }}, \\\"green\\\": "
	"{{ green }}, \\\"blue\\\": {{ blue }}}\","
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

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

/* The light uses state_value_template (the key Home Assistant documents for
 * that component) instead of value_template; both its command topics stay on
 * the contract's cmd/<name> namespace, and its brightness is read from the same
 * state document as its on/off state. */
static const char *const k_dimmable_light_reference =
	"{"
	"\"name\":\"Light\","
	"\"unique_id\":\"lamp01_light\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"state_value_template\":\"{{ 'ON' if value_json.light.on else 'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"command_topic\":\"hq/v1/default/lamp01/cmd/set_light\","
	"\"brightness_state_topic\":\"hq/v1/default/lamp01/state\","
	"\"brightness_value_template\":\"{{ value_json.light.brightness }}\","
	"\"brightness_command_topic\":\"hq/v1/default/lamp01/cmd/set_brightness\","
	"\"brightness_command_template\":\"{\\\"brightness\\\": {{ value }}}\","
	"\"on_command_type\":\"brightness\","
	"\"brightness_scale\":100,"
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

/* The same light without every overridable key: on_command_type ("last") and
 * brightness_scale (255) are Home Assistant defaults and are left out. */
static const char *const k_dimmable_light_defaults_reference =
	"{"
	"\"name\":\"Light\","
	"\"unique_id\":\"lamp01_light\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"state_value_template\":\"{{ 'ON' if value_json.light.on else 'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"command_topic\":\"hq/v1/default/lamp01/cmd/set_light\","
	"\"brightness_state_topic\":\"hq/v1/default/lamp01/state\","
	"\"brightness_value_template\":\"{{ value_json.light.brightness }}\","
	"\"brightness_command_topic\":\"hq/v1/default/lamp01/cmd/set_brightness\","
	"\"device\":{"
	"\"identifiers\":[\"lamp01\"],"
	"\"name\":\"Lamp\","
	"\"manufacturer\":\"hq_platform\","
	"\"model\":\"hq_homeassistant\""
	"}"
	"}";

/* An on/off light carries no brightness key at all: Home Assistant then drives
 * the light through command_topic only. */
static const char *const k_on_off_light_reference =
	"{"
	"\"name\":\"Light\","
	"\"unique_id\":\"lamp01_light\","
	"\"state_topic\":\"hq/v1/default/lamp01/state\","
	"\"state_value_template\":\"{{ 'ON' if value_json.light.on else 'OFF' }}\","
	"\"availability_topic\":\"hq/v1/default/lamp01/availability\","
	"\"command_topic\":\"hq/v1/default/lamp01/cmd/set_light\","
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

	TEST_ASSERT_NOT_NULL_MESSAGE(expected,
				     "reference document is not JSON");
	TEST_ASSERT_NOT_NULL_MESSAGE(produced,
				     "generated document is not JSON");

	if (cJSON_Compare(expected, produced, true) == 0) {
		char message[512];

		(void)snprintf(
			message, sizeof(message),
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
	TEST_ASSERT_EQUAL_STRING(
		"light",
		ha_discovery_component_name(HA_DISCOVERY_COMPONENT_LIGHT));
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

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_availability_topic(&device, topic,
							      sizeof(topic)));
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

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_command_filter(&k_device, topic,
							  sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("hq/v1/default/lamp01/cmd/+", topic);

	/* A command name is one topic level: a separator or a wildcard would
	 * address another entity (or a whole subtree) of the broker. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_command_topic(&k_device, "a/b",
							 topic, sizeof(topic)));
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
			      ha_discovery_config_topic(&k_device, &k_light,
							topic, sizeof(topic)));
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

	/* The dimmable light is its own component, so it gets its own topic. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_config_topic(&k_device,
							&k_dimmable_light,
							topic, sizeof(topic)));
	TEST_ASSERT_EQUAL_STRING("homeassistant/light/lamp01/light/config",
				 topic);

	/* An object id must not add a topic level. */
	ha_discovery_entity_t broken = k_uptime;

	broken.object_id = "sensor/uptime";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_config_topic(&k_device, &broken,
							topic, sizeof(topic)));

	broken.object_id = "uptime";
	broken.component = (ha_discovery_component_t)7;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_config_topic(&k_device, &broken,
							topic, sizeof(topic)));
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
			      ha_discovery_payload(&k_device, &k_button,
						   payload, sizeof(payload)));
	assert_json_matches(k_button_reference, payload);
}

static void test_sensor_payload_matches_reference(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_uptime,
						   payload, sizeof(payload)));
	assert_json_matches(k_uptime_reference, payload);
}

/* ------------------------------------------------------------------------- */
/* Dimmable light                                                            */
/* ------------------------------------------------------------------------- */

static void test_light_payload_matches_reference(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_dimmable_light,
						   payload, sizeof(payload)));
	assert_json_matches(k_dimmable_light_reference, payload);
}

/**
 * The RGB light adds Home Assistant's rgb_* keys to the same entity: the colour
 * is read from the same state document and commanded on its own topic, the
 * brightness pair is untouched, and a light without the RGB pair carries no rgb
 * key at all.
 */
static void test_rgb_light_payload_matches_reference(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_rgb_light,
						   payload, sizeof(payload)));
	assert_json_matches(k_rgb_light_reference, payload);

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_dimmable_light,
						   payload, sizeof(payload)));
	TEST_ASSERT_NULL(strstr(payload, "rgb_"));
}

/** The RGB light works without the brightness pair, and vice versa. */
static void test_rgb_light_pairs_are_independent(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity = k_rgb_light;

	entity.brightness_value_template = NULL;
	entity.brightness_command = NULL;
	entity.brightness_command_template = NULL;
	entity.brightness_scale = 0;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	TEST_ASSERT_NOT_NULL(strstr(payload, "\"rgb_command_topic\""));
	TEST_ASSERT_NULL(strstr(payload, "brightness_"));
}

/** One half of the RGB pair without the other would make the colour optimistic. */
static void test_rgb_light_rejects_a_half_pair(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity = k_rgb_light;

	entity.rgb_value_template = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_rgb_light;
	entity.rgb_command = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	/* The command name is one topic level. */
	entity = k_rgb_light;
	entity.rgb_command = "set/color";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
}

/**
 * The RGB light is larger than the dimmable one. It fits the message limit for a
 * typical identity (the size is pinned: the hq_homeassistant README quotes it)
 * and the builder reports BUFFER_TOO_SMALL, never a truncated document, for the
 * contract-maximum identities.
 */
static void test_rgb_light_payload_size(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	char node_id[HA_TEST_ID_MAX_LEN + 1u];
	char device_name[HA_TEST_ID_MAX_LEN + 1u];
	char site_id[HA_TEST_ID_MAX_LEN + 1u];
	ha_discovery_device_t device = {
		.node_id = "lamp01",
		.device_name = "Lamp",
	};

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &k_rgb_light,
						   payload, sizeof(payload)));
	TEST_ASSERT_TRUE(strlen(payload) + 1u <=
			 HA_DISCOVERY_PAYLOAD_MAX_BYTES);

	(void)memset(node_id, 'n', sizeof(node_id) - 1u);
	node_id[sizeof(node_id) - 1u] = '\0';
	(void)memset(device_name, 'd', sizeof(device_name) - 1u);
	device_name[sizeof(device_name) - 1u] = '\0';
	(void)memset(site_id, 's', sizeof(site_id) - 1u);
	site_id[sizeof(site_id) - 1u] = '\0';
	device.node_id = node_id;
	device.device_name = device_name;
	device.site_id = site_id;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_BUFFER_TOO_SMALL,
			      ha_discovery_payload(&device, &k_rgb_light,
						   payload, sizeof(payload)));
}

/**
 * The light keeps the per-entity contract: one state document, the contract
 * command namespace, and the availability configuration of every other entity.
 */
static void test_light_payload_keeps_the_per_entity_contract(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	char state_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char light_command_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char brightness_command_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	ha_discovery_device_t device = k_device;
	cJSON *document;

	device.site_id = "kitchen";

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &k_dimmable_light,
						   payload, sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);

	/* Byte-identical to what the state/command/document builder produces. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_state_topic(&device, state_topic,
						       sizeof(state_topic)));
	TEST_ASSERT_EQUAL_STRING(state_topic, cJSON_GetObjectItemCaseSensitive(
						      document, "state_topic")
						      ->valuestring);
	TEST_ASSERT_EQUAL_STRING(state_topic,
				 cJSON_GetObjectItemCaseSensitive(
					 document, "brightness_state_topic")
					 ->valuestring);

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_command_topic(
				      &device, "set_light", light_command_topic,
				      sizeof(light_command_topic)));
	TEST_ASSERT_EQUAL_STRING(
		light_command_topic,
		cJSON_GetObjectItemCaseSensitive(document, "command_topic")
			->valuestring);
	TEST_ASSERT_EQUAL_INT(
		HA_DISCOVERY_OK,
		ha_discovery_command_topic(&device, "set_brightness",
					   brightness_command_topic,
					   sizeof(brightness_command_topic)));
	TEST_ASSERT_EQUAL_STRING(brightness_command_topic,
				 cJSON_GetObjectItemCaseSensitive(
					 document, "brightness_command_topic")
					 ->valuestring);

	/* Availability is shared, not duplicated: one topic, HA's default
	 * payloads. */
	TEST_ASSERT_EQUAL_STRING(
		"hq/v1/kitchen/lamp01/availability",
		cJSON_GetObjectItemCaseSensitive(document, "availability_topic")
			->valuestring);
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document,
							  "payload_available"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "payload_not_available"));

	/* state_value_template is the light key; the switch/sensor key must not
	 * appear on a light (Home Assistant ignores it there). */
	TEST_ASSERT_NOT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "state_value_template"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "value_template"));

	cJSON_Delete(document);
}

/**
 * The on/off command of a light is a switch-style payload on command_topic: a
 * description that overrides payload_on/payload_off (or maps them through a
 * command template) carries those keys, so the command handler sees the
 * documented {"on": ...} / {"brightness": ...} objects.
 */
static void test_light_payload_carries_the_on_off_command_mapping(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity = k_dimmable_light;
	cJSON *document;

	entity.command_template =
		"{\"on\": {{ 'true' if value == 'ON' else 'false' }}}";
	entity.payload_on = "ON";
	entity.payload_off = "OFF";

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);

	/* The mapping of the switch-style payload is carried like on a switch:
	 * an explicitly set payload_on/payload_off carries the key, so a
	 * description that overrides Home Assistant's "ON"/"OFF" is honoured. */
	TEST_ASSERT_EQUAL_STRING(
		"ON", cJSON_GetObjectItemCaseSensitive(document, "payload_on")
			      ->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"OFF", cJSON_GetObjectItemCaseSensitive(document, "payload_off")
			       ->valuestring);
	TEST_ASSERT_EQUAL_STRING(
		"{\"on\": {{ 'true' if value == 'ON' else 'false' }}}",
		cJSON_GetObjectItemCaseSensitive(document, "command_template")
			->valuestring);

	cJSON_Delete(document);
}

static void test_light_payload_omits_defaults(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	cJSON *document;

	/* The leanest dimmable light: HA's default on_command_type ("last") and
	 * brightness_scale (255) must be absent, not restated. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device,
						   &k_dimmable_light_defaults,
						   payload, sizeof(payload)));
	assert_json_matches(k_dimmable_light_defaults_reference, payload);

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "on_command_type"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "brightness_scale"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "brightness_command_template"));
	cJSON_Delete(document);

	/* An explicit "last" is the default as well and stays out. */
	{
		ha_discovery_entity_t entity = k_dimmable_light_defaults;

		entity.on_command_type = "last";
		TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
				      ha_discovery_payload(&k_device, &entity,
							   payload,
							   sizeof(payload)));
		document = cJSON_Parse(payload);
		TEST_ASSERT_NOT_NULL(document);
		TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
			document, "on_command_type"));
		cJSON_Delete(document);
	}

	/* A light without the brightness pair carries no brightness key at all,
	 * and stays a valid on/off light. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_on_off_light,
						   payload, sizeof(payload)));
	assert_json_matches(k_on_off_light_reference, payload);

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "brightness_state_topic"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "brightness_value_template"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "brightness_command_topic"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "brightness_scale"));
	cJSON_Delete(document);
}

static void test_light_payload_rejects_invalid_brightness(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity;

	/* One half of the brightness pair without the other would make Home
	 * Assistant read or command a brightness the device cannot confirm. */
	entity = k_dimmable_light;
	entity.brightness_value_template = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_dimmable_light;
	entity.brightness_command = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_dimmable_light;
	entity.brightness_command = "";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	/* The command name is one topic level: a separator would address another
	 * entity of the broker. */
	entity = k_dimmable_light;
	entity.brightness_command = "set/brightness";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity = k_dimmable_light;
	entity.brightness_command = "+";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	/* A light without an on/off command cannot be switched. */
	entity = k_dimmable_light;
	entity.command = NULL;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
}

static void test_light_payload_validates_scale_and_command_type(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	ha_discovery_entity_t entity = k_dimmable_light;
	cJSON *document;

	/* 0 means "use Home Assistant's default (255)"; a negative value violates
	 * Home Assistant's brightness_scale >= 1 rule. */
	entity.brightness_scale = -1;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity.brightness_scale = HA_DISCOVERY_BRIGHTNESS_SCALE_MAX + 1;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	/* 0 selects the default and is left out of the document. */
	entity.brightness_scale = 0;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "brightness_scale"));
	cJSON_Delete(document);

	/* The documented bounds themselves are accepted. */
	entity.brightness_scale = HA_DISCOVERY_BRIGHTNESS_SCALE_MIN;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_EQUAL_INT(
		HA_DISCOVERY_BRIGHTNESS_SCALE_MIN,
		cJSON_GetObjectItemCaseSensitive(document, "brightness_scale")
			->valueint);
	cJSON_Delete(document);

	entity.brightness_scale = HA_DISCOVERY_BRIGHTNESS_SCALE_MAX;
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_EQUAL_INT(
		HA_DISCOVERY_BRIGHTNESS_SCALE_MAX,
		cJSON_GetObjectItemCaseSensitive(document, "brightness_scale")
			->valueint);
	cJSON_Delete(document);

	/* on_command_type is one of the three documented values. */
	entity = k_dimmable_light;
	entity.on_command_type = "sometimes";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_INVALID_ARGUMENT,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));

	entity.on_command_type = "first";
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &entity, payload,
						   sizeof(payload)));
	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_EQUAL_STRING("first", cJSON_GetObjectItemCaseSensitive(
						  document, "on_command_type")
						  ->valuestring);
	cJSON_Delete(document);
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

	identifiers =
		cJSON_GetObjectItemCaseSensitive(device_block, "identifiers");
	TEST_ASSERT_TRUE(cJSON_IsArray(identifiers));
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(identifiers));
	TEST_ASSERT_EQUAL_STRING(
		"lamp01", cJSON_GetArrayItem(identifiers, 0)->valuestring);

	TEST_ASSERT_EQUAL_STRING("Kitchen lamp",
				 cJSON_GetObjectItemCaseSensitive(device_block,
								  "name")
					 ->valuestring);
	TEST_ASSERT_EQUAL_STRING("ACME", cJSON_GetObjectItemCaseSensitive(
						 device_block, "manufacturer")
						 ->valuestring);
	TEST_ASSERT_EQUAL_STRING("Lamp-1", cJSON_GetObjectItemCaseSensitive(
						   device_block, "model")
						   ->valuestring);
	TEST_ASSERT_EQUAL_STRING("1.2.3", cJSON_GetObjectItemCaseSensitive(
						  device_block, "sw_version")
						  ->valuestring);

	cJSON_Delete(document);
}

static void test_payload_omits_absent_optional_members(void)
{
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	cJSON *document;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&k_device, &k_button,
						   payload, sizeof(payload)));

	document = cJSON_Parse(payload);
	TEST_ASSERT_NOT_NULL(document);

	/* A sensor-only key must not appear on a binary sensor, and an empty
	 * optional value must be absent instead of empty. */
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "command_topic"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "unit_of_measurement"));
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
			      ha_discovery_payload(&k_device, &k_button,
						   payload, 0));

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
	char node_id[HA_TEST_ID_MAX_LEN + 1u];
	char device_name[HA_TEST_ID_MAX_LEN + 1u];
	char site_id[HA_TEST_ID_MAX_LEN + 1u];
	ha_discovery_device_t device = {
		.node_id = "smart_home_ha",
		.device_name = "Smart Home HA",
	};
	/* Every optional light key present, on the leanest and on the worst-case
	 * device. */
	ha_discovery_entity_t worst = k_dimmable_light;

	worst.command_template =
		"{\"on\": {{ 'true' if value == 'ON' else 'false' }}}";
	worst.payload_on = "ON";
	worst.payload_off = "OFF";
	worst.brightness_command_template = "{\"brightness\": {{ value }}}";
	worst.brightness_scale = HA_DISCOVERY_BRIGHTNESS_SCALE_MAX;

	/* The whole document must fit one MQTT message of the platform client,
	 * otherwise it could never be published. */
	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &k_light, payload,
						   sizeof(payload)));
	TEST_ASSERT_TRUE(strlen(payload) + 1u <=
			 HA_DISCOVERY_PAYLOAD_MAX_BYTES);

	/* The reason the bound is 1536 and not 512: even the leanest dimmable
	 * light document (no command template, no scale override, HA's default
	 * on_command_type) does not fit the historical 512-byte message. Without
	 * this proof the raised bound would be an unexplained relaxation. The
	 * exact size is pinned because the Kconfig help of
	 * MQTT_APP_MESSAGE_MAX_LEN and docs/KCONFIG_GUIDE.md quote it, on this
	 * typical identity. */
	device.node_id = "lamp01";
	device.device_name = "Lamp";

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device,
						   &k_dimmable_light_defaults,
						   payload, sizeof(payload)));
	TEST_ASSERT_EQUAL_size_t(560u, strlen(payload) + 1u);
	TEST_ASSERT_TRUE(strlen(payload) + 1u > 512u);

	device.node_id = "smart_home_ha";
	device.device_name = "Smart Home HA";

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &worst, payload,
						   sizeof(payload)));
	TEST_ASSERT_TRUE(strlen(payload) + 1u <=
			 HA_DISCOVERY_PAYLOAD_MAX_BYTES);

	/* The contract bounds of the device identity
	 * (HQ_INTEGRATION_ID_MAX_LEN, HQ_INTEGRATION_NAME_MAX_LEN and
	 * HQ_INTEGRATION_SITE_MAX_LEN, all 64): every topic repeats the id, so
	 * this is the largest document the platform adapter can produce. Its
	 * entity set emits this key shape (no command_template, Home Assistant's
	 * default on_command_type) and its device block carries no sw_version. */
	(void)memset(node_id, 'n', sizeof(node_id) - 1u);
	node_id[sizeof(node_id) - 1u] = '\0';
	(void)memset(device_name, 'd', sizeof(device_name) - 1u);
	device_name[sizeof(device_name) - 1u] = '\0';
	(void)memset(site_id, 's', sizeof(site_id) - 1u);
	site_id[sizeof(site_id) - 1u] = '\0';

	ha_discovery_entity_t platform_light = k_dimmable_light;

	platform_light.on_command_type = NULL;

	device.node_id = node_id;
	device.device_name = device_name;
	device.site_id = site_id;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_OK,
			      ha_discovery_payload(&device, &platform_light, payload,
						   sizeof(payload)));
	/* Pinned: this size is quoted by the Kconfig help of
	 * MQTT_APP_MESSAGE_MAX_LEN and by docs/KCONFIG_GUIDE.md. */
	TEST_ASSERT_EQUAL_size_t(1396u, strlen(payload) + 1u);

	/* A product that describes its own entity set with the same maximum
	 * identities *and* every optional key is the case the bound cannot
	 * carry; the builder refuses it instead of truncating a document Home
	 * Assistant would reject. */
	device.sw_version = "0123456789abcdef";
	worst.name = device_name;

	TEST_ASSERT_EQUAL_INT(HA_DISCOVERY_ERR_BUFFER_TOO_SMALL,
			      ha_discovery_payload(&device, &worst, payload,
						   sizeof(payload)));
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
	RUN_TEST(test_light_payload_matches_reference);
	RUN_TEST(test_rgb_light_payload_matches_reference);
	RUN_TEST(test_rgb_light_pairs_are_independent);
	RUN_TEST(test_rgb_light_rejects_a_half_pair);
	RUN_TEST(test_rgb_light_payload_size);
	RUN_TEST(test_light_payload_keeps_the_per_entity_contract);
	RUN_TEST(test_light_payload_carries_the_on_off_command_mapping);
	RUN_TEST(test_light_payload_omits_defaults);
	RUN_TEST(test_light_payload_rejects_invalid_brightness);
	RUN_TEST(test_light_payload_validates_scale_and_command_type);
	RUN_TEST(test_payload_carries_the_device_block);
	RUN_TEST(test_payload_omits_absent_optional_members);
	RUN_TEST(test_payload_escapes_values);
	RUN_TEST(test_payload_rejects_invalid_descriptions);
	RUN_TEST(test_payload_buffer_is_bounded);
	RUN_TEST(test_payload_defaults_can_be_overridden);
	RUN_TEST(test_payload_fits_the_transport_limit);
	return UNITY_END();
}
