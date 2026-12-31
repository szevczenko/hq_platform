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
 *   - the `light` entity is a dimmable light: one `light` document that reads
 *     both `light.on` and `light.brightness` from the state document and
 *     commands them on `cmd/set_light` and `cmd/set_brightness`,
 *   - publish_state uses the contract state topic,
 *   - the command subscription uses hq/v1/<site>/<id>/cmd/+ and answers on
 *     hq/v1/<site>/<id>/cmd/<name>/res, for the on/off command (raw `ON`/`OFF`
 *     payloads arrive wrapped as {"payload":"ON"}) and for brightness
 *     ({"brightness": N}, including the out-of-bounds rejection),
 *   - deinit publishes `offline` and releases the transport.
 *
 * The discovery wire format itself is covered by ha_discovery_test.c, and the
 * wire behaviour of the whole flow against a real broker by
 * ha_broker_test.c.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "hq_integration.h"
#include "smart_home_entities.h"
#include "mqtt_app_mock.h"

#ifdef HQ_TEST_GENERATED_ENTITIES
/* Generated into the build directory from contracts/devices/rgb_lamp.yaml. */
#define HQ_CONTRACT_INTEGRATION_ENTITIES
#include "hq_contract_rgb_lamp.h"
#endif

#include "unity.h"

/* ------------------------------------------------------------------------- */
/* Fixtures and helpers                                                       */
/* ------------------------------------------------------------------------- */

#define HA_NODE_ID "lamp01"
#define HA_STATE_TOPIC "hq/v1/default/lamp01/state"
#define HA_AVAILABILITY_TOPIC "hq/v1/default/lamp01/availability"
#define HA_COMMAND_FILTER "hq/v1/default/lamp01/cmd/+"
#define HA_LIGHT_DISCOVERY_TOPIC "homeassistant/light/lamp01/light/config"
/** The platform brightness range (SMART_HOME_BRIGHTNESS_MAX). */
#define HA_BRIGHTNESS_MAX 100

/* TLS material of a verified session: the form the transport accepts (a path
 * inside the device certificate store). The values never leave the mock. */
#define HA_TEST_CA_PATH "/cert/test_ca.pem"
#define HA_TEST_CLIENT_CERT_PATH "/cert/test_client.crt"
#define HA_TEST_CLIENT_KEY_PATH "/cert/test_client.key"

static const hq_integration_config_t k_config = {
	.endpoint = "mqtt://broker.local:1883",
	.integration_id = HA_NODE_ID,
	.credential = "secret",
	.device_name = "Lamp",
	.entities = smart_home_entities,
	.entity_count = SMART_HOME_ENTITY_COUNT,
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

/**
 * Command handler of a lamp that owns `light.on` / `light.brightness` and the
 * documented brightness range, so the suite exercises the documented command
 * contract end to end (the adapter itself does no brightness policy).
 */
typedef struct {
	bool on;
	int brightness;
	unsigned calls;
	char last_name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1u];
} lamp_recorder_t;

static lamp_recorder_t s_lamp;

static hq_integration_command_result_t
lamp_on_command(const hq_integration_command_t *command, char *response_json,
		size_t response_size, void *user_data)
{
	lamp_recorder_t *lamp = user_data;
	cJSON *root;
	cJSON *member;
	bool handled = false;

	lamp->calls++;
	(void)snprintf(lamp->last_name, sizeof(lamp->last_name), "%s",
		       command->name);

	root = cJSON_Parse(command->payload_json);
	TEST_ASSERT_NOT_NULL_MESSAGE(root, command->payload_json);

	if (strcmp(command->name, "set_light") == 0) {
		member = cJSON_GetObjectItemCaseSensitive(root, "on");
		if (cJSON_IsBool(member)) {
			lamp->on = cJSON_IsTrue(member);
			handled = true;
		} else {
			/* What Home Assistant publishes on a raw command topic. */
			member = cJSON_GetObjectItemCaseSensitive(root, "payload");
			if (cJSON_IsString(member)) {
				if (strcmp(member->valuestring, "ON") == 0) {
					lamp->on = true;
					handled = true;
				} else if (strcmp(member->valuestring, "OFF") == 0) {
					lamp->on = false;
					handled = true;
				}
			}
		}

		if (!handled) {
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"missing on/off payload\"}");
			cJSON_Delete(root);
			return HQ_INTEGRATION_COMMAND_REJECTED;
		}

		(void)snprintf(response_json, response_size,
			       "{\"on\":%s,\"brightness\":%d}",
			       lamp->on ? "true" : "false", lamp->brightness);
		cJSON_Delete(root);
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	if (strcmp(command->name, "set_brightness") == 0) {
		member = cJSON_GetObjectItemCaseSensitive(root, "brightness");
		if (!cJSON_IsNumber(member)) {
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"missing brightness\"}");
			cJSON_Delete(root);
			return HQ_INTEGRATION_COMMAND_REJECTED;
		}

		if (member->valuedouble < 0.0 ||
		    member->valuedouble > HA_BRIGHTNESS_MAX) {
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"brightness out of "
				       "range\",\"min\":0,\"max\":%d}",
				       HA_BRIGHTNESS_MAX);
			cJSON_Delete(root);
			return HQ_INTEGRATION_COMMAND_REJECTED;
		}

		lamp->brightness = member->valueint;
		lamp->on = lamp->brightness > 0;
		(void)snprintf(response_json, response_size,
			       "{\"brightness\":%d,\"on\":%s}", lamp->brightness,
			       lamp->on ? "true" : "false");
		cJSON_Delete(root);
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	cJSON_Delete(root);
	return HQ_INTEGRATION_COMMAND_UNHANDLED;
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

/** Parse the discovery document of @p topic; the caller deletes it. */
static cJSON *discovery_document(const char *topic)
{
	int index = find_publish(topic, 0);
	cJSON *document;

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index, topic);
	document = cJSON_Parse(mock_publishes[index].message);
	TEST_ASSERT_NOT_NULL_MESSAGE(document, mock_publishes[index].message);

	return document;
}

/** Assert the string member @p key of @p document equals @p expected. */
static void assert_string_member(const cJSON *document, const char *key,
				 const char *expected)
{
	const cJSON *member =
		cJSON_GetObjectItemCaseSensitive(document, key);

	TEST_ASSERT_TRUE_MESSAGE(cJSON_IsString(member), key);
	TEST_ASSERT_EQUAL_STRING(expected, member->valuestring);
}

static bool init_integration(void)
{
	return hq_integration_init(&k_config) == HQ_INTEGRATION_OK;
}

/** Register the lamp handler of the documented command contract. */
static void register_lamp_handler(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(lamp_on_command, &s_lamp));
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

	/* An `mqtts://` endpoint without a CA has no trust anchor and is
	 * refused: the adapter never starts an unverified TLS session. */
	config.endpoint = "mqtts://broker.local:8883";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));
	TEST_ASSERT_FALSE(mock_verified.called);
	TEST_ASSERT_NULL(mock_config_validator);

	/* With the TLS material of the contract it is a valid session. */
	config.ca_path = HA_TEST_CA_PATH;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
}

static void test_mqtts_without_a_ca_is_rejected(void)
{
	hq_integration_config_t config = k_config;
	hq_integration_status_t status;

	config.endpoint = "mqtts://broker.local:8883";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* The refusal happens before any transport state is touched: nothing was
	 * applied and no reconnect gate was registered. */
	TEST_ASSERT_FALSE(mock_verified.called);
	TEST_ASSERT_NULL(mock_config_validator);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_EQUAL_INT(0, mock_deinit_count);
}

static void test_tls_material_on_a_plaintext_endpoint_is_rejected(void)
{
	hq_integration_config_t config = k_config;

	/* A CA the plaintext session cannot use. */
	config.ca_path = HA_TEST_CA_PATH;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* ... and a client identity without a TLS endpoint, complete or not. */
	config.ca_path = NULL;
	config.client_cert_path = HA_TEST_CLIENT_CERT_PATH;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.client_cert_path = NULL;
	config.client_key_path = HA_TEST_CLIENT_KEY_PATH;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_FALSE(mock_verified.called);
}

static void test_mqtts_with_half_a_client_identity_is_rejected(void)
{
	hq_integration_config_t config = k_config;

	config.endpoint = "mqtts://broker.local:8883";
	config.ca_path = HA_TEST_CA_PATH;

	/* A certificate without its key (and vice versa) is a half-specified
	 * identity the transport cannot use. */
	config.client_cert_path = HA_TEST_CLIENT_CERT_PATH;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.client_cert_path = NULL;
	config.client_key_path = HA_TEST_CLIENT_KEY_PATH;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_FALSE(mock_verified.called);
}

static void test_mqtts_init_applies_a_verified_transport(void)
{
	hq_integration_config_t config = k_config;
	bool ssl_enabled = false;
	bool skip_verify = true;
	mqtt_cert_source_t source = MQTT_CERT_SOURCE_NONE;
	const char *value = NULL;

	config.endpoint = "mqtts://broker.local:8883";
	config.ca_path = HA_TEST_CA_PATH;
	config.client_cert_path = HA_TEST_CLIENT_CERT_PATH;
	config.client_key_path = HA_TEST_CLIENT_KEY_PATH;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	/* The endpoint, identity and TLS material reach the transport through
	 * the verified apply, never through the raw setter sequence. */
	TEST_ASSERT_TRUE(mock_verified.called);
	TEST_ASSERT_EQUAL_INT(1, mock_verified.apply_count);
	TEST_ASSERT_EQUAL_INT(MQTT_VERIFIED_CONFIG_OK,
			      (int)mock_verified.status);
	TEST_ASSERT_EQUAL_STRING("mqtts://broker.local:8883",
				 mock_verified.address);
	TEST_ASSERT_EQUAL_STRING(HA_NODE_ID, mock_verified.client_id);
	TEST_ASSERT_EQUAL_STRING(HA_NODE_ID, mock_verified.username);
	TEST_ASSERT_EQUAL_STRING("secret", mock_verified.password);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CA_PATH, mock_verified.ca_path);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CLIENT_CERT_PATH,
				 mock_verified.client_cert_path);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CLIENT_KEY_PATH,
				 mock_verified.client_key_path);

	/* The result is a *verified* session: TLS on, verification on, and every
	 * certificate of the contract installed. */
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&ssl_enabled,
					      MQTT_CONFIG_VALUE_SSL));
	TEST_ASSERT_TRUE(ssl_enabled);
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&skip_verify,
					      MQTT_CONFIG_VALUE_SKIP_VERIFY));
	TEST_ASSERT_FALSE(skip_verify);

	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, &value,
						     MQTT_CONFIG_VALUE_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_FILE_PATH, (int)source);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CA_PATH, value);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, &value,
						     MQTT_CONFIG_VALUE_CLIENT_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_FILE_PATH, (int)source);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CLIENT_CERT_PATH, value);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, &value,
						     MQTT_CONFIG_VALUE_CLIENT_KEY));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_FILE_PATH, (int)source);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CLIENT_KEY_PATH, value);

	/* Reconnects reuse that snapshot through the configuration-owner gate. */
	TEST_ASSERT_NOT_NULL(mock_config_validator);
}

static void test_mqtts_without_client_identity_is_a_verified_session(void)
{
	hq_integration_config_t config = k_config;
	mqtt_cert_source_t source = MQTT_CERT_SOURCE_FILE_PATH;
	bool ssl_enabled = false;
	bool skip_verify = true;

	config.endpoint = "mqtts://broker.local:8883";
	config.ca_path = HA_TEST_CA_PATH;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	TEST_ASSERT_TRUE(mock_verified.called);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CA_PATH, mock_verified.ca_path);
	TEST_ASSERT_EQUAL_STRING("", mock_verified.client_cert_path);
	TEST_ASSERT_EQUAL_STRING("", mock_verified.client_key_path);

	TEST_ASSERT_TRUE(mqtt_config_get_bool(&ssl_enabled,
					      MQTT_CONFIG_VALUE_SSL));
	TEST_ASSERT_TRUE(ssl_enabled);
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&skip_verify,
					      MQTT_CONFIG_VALUE_SKIP_VERIFY));
	TEST_ASSERT_FALSE(skip_verify);

	/* Server-only TLS: the CA is installed and the client identity is not. */
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, NULL,
						     MQTT_CONFIG_VALUE_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_FILE_PATH, (int)source);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, NULL,
						     MQTT_CONFIG_VALUE_CLIENT_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, NULL,
						     MQTT_CONFIG_VALUE_CLIENT_KEY));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);

	TEST_ASSERT_NOT_NULL(mock_config_validator);
}

static void test_mqtt_init_keeps_the_tls_material_of_a_previous_apply(void)
{
	hq_integration_config_t config = k_config;
	mqtt_verified_config_t external;
	bool ssl_enabled = false;
	bool skip_verify = true;

	/* A consumer that applied the verified transport itself (the rejected
	 * "external owner" composition) ...
	 */
	memset(&external, 0, sizeof(external));
	external.address = "mqtts://broker.local:8883";
	external.client_id = HA_NODE_ID;
	external.username = HA_NODE_ID;
	external.password = "secret";
	external.ca_path = HA_TEST_CA_PATH;
	external.client_cert_path = HA_TEST_CLIENT_CERT_PATH;
	external.client_key_path = HA_TEST_CLIENT_KEY_PATH;
	TEST_ASSERT_EQUAL_INT(MQTT_VERIFIED_CONFIG_OK,
			      (int)mqtt_config_apply_verified(&external));
	TEST_ASSERT_TRUE(mock_config_validator != NULL);

	/* ... then initializes the integration with the same contract values. */
	config.endpoint = "mqtts://broker.local:8883";
	config.ca_path = HA_TEST_CA_PATH;
	config.client_cert_path = HA_TEST_CLIENT_CERT_PATH;
	config.client_key_path = HA_TEST_CLIENT_KEY_PATH;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	/* The adapter owns the snapshot, so the second apply re-establishes
	 * exactly the same verified session: TLS material, verification and the
	 * gate all survive. */
	TEST_ASSERT_EQUAL_INT(2, mock_verified.apply_count);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CA_PATH, mock_verified.ca_path);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CLIENT_CERT_PATH,
				 mock_verified.client_cert_path);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CLIENT_KEY_PATH,
				 mock_verified.client_key_path);

	TEST_ASSERT_TRUE(mqtt_config_get_bool(&ssl_enabled,
					      MQTT_CONFIG_VALUE_SSL));
	TEST_ASSERT_TRUE(ssl_enabled);
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&skip_verify,
					      MQTT_CONFIG_VALUE_SKIP_VERIFY));
	TEST_ASSERT_FALSE(skip_verify);
	TEST_ASSERT_EQUAL_STRING(HA_TEST_CA_PATH,
				 mqtt_config_get_cert(MQTT_CONFIG_VALUE_CERT));
	TEST_ASSERT_EQUAL_STRING(
		HA_TEST_CLIENT_CERT_PATH,
		mqtt_config_get_cert(MQTT_CONFIG_VALUE_CLIENT_CERT));
	TEST_ASSERT_EQUAL_STRING(
		HA_TEST_CLIENT_KEY_PATH,
		mqtt_config_get_cert(MQTT_CONFIG_VALUE_CLIENT_KEY));
	TEST_ASSERT_NOT_NULL(mock_config_validator);
}

static void test_mqtt_init_does_not_touch_the_verified_apply(void)
{
	bool ssl_enabled = true;
	bool skip_verify = true;

	/* The plaintext session must not go through the verified apply ... */
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_FALSE(mock_verified.called);
	TEST_ASSERT_NULL(mock_config_validator);

	/* ... and keeps every historical transport value of the contract. */
	TEST_ASSERT_EQUAL_STRING("mqtt://broker.local:1883",
				 mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS));
	TEST_ASSERT_EQUAL_STRING(
		HA_NODE_ID, mqtt_config_get_string(MQTT_CONFIG_VALUE_CLIENT_ID));
	TEST_ASSERT_EQUAL_STRING(
		HA_NODE_ID, mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING(
		"secret", mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&ssl_enabled,
					      MQTT_CONFIG_VALUE_SSL));
	TEST_ASSERT_FALSE(ssl_enabled);
	/* A plaintext session never lowers or raises verification. */
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&skip_verify,
					      MQTT_CONFIG_VALUE_SKIP_VERIFY));
	TEST_ASSERT_FALSE(skip_verify);
}

static void test_init_publishes_discovery_for_the_entity_set(void)
{
	cJSON *light;
	cJSON *device;
	cJSON *identifiers;

	TEST_ASSERT_TRUE(init_integration());

	/* One document per entity of the example entity set, on the discovery
	 * topic Home Assistant subscribes to. The light is a `light` (dimmable)
	 * entity, not a `switch` plus a brightness widget. */
	assert_publish_is_json(HA_LIGHT_DISCOVERY_TOPIC);
	assert_publish_is_json("homeassistant/sensor/lamp01/uptime/config");
	assert_publish_is_json(
		"homeassistant/binary_sensor/lamp01/online/config");

	/* Nothing is published on the old `switch` domain any more: an on/off
	 * switch plus a separate brightness widget would be two controls for one
	 * lamp. */
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on("homeassistant/"
						    "switch/lamp01/light/"
						    "config"));

	/* The light document is a complete entity of the device: it names the
	 * device of the state document and belongs to the same discovery node. */
	light = discovery_document(HA_LIGHT_DISCOVERY_TOPIC);
	assert_string_member(light, "name", "Light");
	assert_string_member(light, "unique_id", "lamp01_light");
	device = cJSON_GetObjectItemCaseSensitive(light, "device");
	TEST_ASSERT_TRUE(cJSON_IsObject(device));
	identifiers = cJSON_GetObjectItemCaseSensitive(device, "identifiers");
	TEST_ASSERT_TRUE(cJSON_IsArray(identifiers));
	TEST_ASSERT_EQUAL_STRING(
		"lamp01",
		cJSON_GetArrayItem(identifiers, 0)->valuestring);
	cJSON_Delete(light);

	/* The device becomes available together with its description. */
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(HA_AVAILABILITY_TOPIC));
	TEST_ASSERT_EQUAL_STRING(
		"online", mock_publishes[find_publish(HA_AVAILABILITY_TOPIC, 0)]
				  .message);
}

static void test_every_entity_carries_the_shared_contract_keys(void)
{
	static const char *const topics[] = {
		HA_LIGHT_DISCOVERY_TOPIC,
		"homeassistant/sensor/lamp01/uptime/config",
		"homeassistant/binary_sensor/lamp01/online/config",
	};

	TEST_ASSERT_TRUE(init_integration());

	for (size_t index = 0; index < sizeof(topics) / sizeof(topics[0]);
	     index++) {
		cJSON *document = discovery_document(topics[index]);

		/* One state document, one availability topic: the entities of the
		 * set describe the same device and never repeat the payloads the
		 * availability topic carries. */
		assert_string_member(document, "state_topic", HA_STATE_TOPIC);
		assert_string_member(document, "availability_topic",
				     HA_AVAILABILITY_TOPIC);
		TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
			document, "payload_available"));
		TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
			document, "payload_not_available"));
		cJSON_Delete(document);
	}
}

static void test_discovery_document_describes_the_contract_topics(void)
{
	cJSON *document;

	TEST_ASSERT_TRUE(init_integration());

	document = discovery_document(HA_LIGHT_DISCOVERY_TOPIC);

	/* The state of the light is read from the contract state document, and
	 * the key is the one Home Assistant documents for a light. */
	assert_string_member(document, "state_topic", HA_STATE_TOPIC);
	assert_string_member(document, "state_value_template",
			     "{{ 'ON' if value_json.light.on else 'OFF' }}");
	assert_string_member(document, "availability_topic",
			     HA_AVAILABILITY_TOPIC);

	/* Both writable members of the entity are commanded on the contract
	 * command namespace, never on a Home Assistant specific topic. */
	assert_string_member(document, "command_topic",
			     "hq/v1/default/lamp01/cmd/set_light");
	assert_string_member(document, "brightness_command_topic",
			     "hq/v1/default/lamp01/cmd/set_brightness");

	cJSON_Delete(document);
}

static void test_light_document_discovers_the_brightness(void)
{
	cJSON *document;
	cJSON *scale;

	TEST_ASSERT_TRUE(init_integration());

	document = discovery_document(HA_LIGHT_DISCOVERY_TOPIC);

	/* The default light has no colour: a zeroed configuration keeps the
	 * dimmable light of the example entity set. */
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "rgb_command_topic"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "rgb_state_topic"));
	/* `light.brightness` is read from the same state document ... */
	assert_string_member(document, "brightness_state_topic", HA_STATE_TOPIC);
	assert_string_member(document, "brightness_value_template",
			     "{{ value_json.light.brightness }}");

	/* ... and commanded with the platform payload shape. */
	assert_string_member(document, "brightness_command_template",
			     "{\"brightness\": {{ value }}}");

	/* The range is the documented lamp range, so Home Assistant converts
	 * between its own 0..255 brightness and 0..brightness_scale. */
	scale = cJSON_GetObjectItemCaseSensitive(document, "brightness_scale");
	TEST_ASSERT_TRUE(cJSON_IsNumber(scale));
	TEST_ASSERT_EQUAL_INT(HA_BRIGHTNESS_MAX, scale->valueint);
	TEST_ASSERT_EQUAL_INT(SMART_HOME_BRIGHTNESS_MAX,
			      scale->valueint);

	/* The on/off command keeps Home Assistant's canonical ON/OFF payload:
	 * `payload_on`/`payload_off` would repeat the default and are omitted. */
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "payload_on"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "payload_off"));

	/* `on_command_type` stays at Home Assistant's default ("last"), which the
	 * state document supports: the brightness command arrives before the
	 * on/off command and the last one wins. */
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "on_command_type"));

	cJSON_Delete(document);
}

/** init() with the RGB light of the example entity set. */
static bool init_integration_rgb(void)
{
	hq_integration_config_t config = k_config;

	config.entities = smart_home_entities_rgb;
	return hq_integration_init(&config) == HQ_INTEGRATION_OK;
}

static void test_rgb_light_document_discovers_the_colour(void)
{
	cJSON *document;

	TEST_ASSERT_TRUE(init_integration_rgb());

	/* Still ONE light entity: same topic, same unique id, brightness pair
	 * unchanged, plus Home Assistant's rgb_* keys. */
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(HA_LIGHT_DISCOVERY_TOPIC));
	document = discovery_document(HA_LIGHT_DISCOVERY_TOPIC);
	assert_string_member(document, "unique_id", "lamp01_light");
	assert_string_member(document, "brightness_command_topic",
			     "hq/v1/default/lamp01/cmd/set_brightness");

	/* The colour is read from the same state document and commanded on its
	 * own contract topic with the platform payload shape. */
	assert_string_member(document, "rgb_state_topic", HA_STATE_TOPIC);
	assert_string_member(document, "rgb_value_template",
			     "{{ value_json.light.rgb | join(',') }}");
	assert_string_member(document, "rgb_command_topic",
			     "hq/v1/default/lamp01/cmd/set_color");
	assert_string_member(
		document, "rgb_command_template",
		"{\"red\": {{ red }}, \"green\": {{ green }}, "
		"\"blue\": {{ blue }}}");
	cJSON_Delete(document);

	/* The rest of the entity set is unchanged. */
	assert_publish_is_json("homeassistant/sensor/lamp01/uptime/config");
	assert_publish_is_json(
		"homeassistant/binary_sensor/lamp01/online/config");
}

static void test_rgb_light_does_not_leak_into_the_next_session(void)
{
	cJSON *document;

	TEST_ASSERT_TRUE(init_integration_rgb());
	hq_integration_deinit();
	mqtt_app_mock_reset();

	TEST_ASSERT_TRUE(init_integration());
	document = discovery_document(HA_LIGHT_DISCOVERY_TOPIC);
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "rgb_command_topic"));
	cJSON_Delete(document);
}

static void test_set_color_command_is_delivered_with_the_colour(void)
{
	int result_index;

	TEST_ASSERT_TRUE(init_integration_rgb());

	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = "{\"ok\":true,\"rgb\":[255,128,0]}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));

	/* The payload of `rgb_command_template`. */
	mqtt_app_mock_deliver_message(
		"hq/v1/default/lamp01/cmd/set_color",
		"{\"red\": 255, \"green\": 128, \"blue\": 0}",
		strlen("{\"red\": 255, \"green\": 128, \"blue\": 0}"));

	TEST_ASSERT_EQUAL_INT(1, s_recorder.calls);
	TEST_ASSERT_EQUAL_STRING("set_color", s_recorder.name);
	TEST_ASSERT_EQUAL_STRING("{\"red\": 255, \"green\": 128, \"blue\": 0}",
				 s_recorder.payload);

	result_index = find_publish("hq/v1/default/lamp01/cmd/set_color/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);
	TEST_ASSERT_EQUAL_STRING("{\"ok\":true,\"rgb\":[255,128,0]}",
				 mock_publishes[result_index].message);
}

static void test_discovery_documents_fit_the_transport_limit(void)
{
	static const char *const topics[] = {
		HA_LIGHT_DISCOVERY_TOPIC,
		"homeassistant/sensor/lamp01/uptime/config",
		"homeassistant/binary_sensor/lamp01/online/config",
	};

	TEST_ASSERT_TRUE(init_integration());

	/* Every document must be one message of the MQTT client. The double keeps
	 * the client's bound, so a record that were silently truncated would show
	 * up here as a parse failure or as a document at the bound. */
	for (size_t index = 0; index < sizeof(topics) / sizeof(topics[0]);
	     index++) {
		int publish = find_publish(topics[index], 0);
		cJSON *document;

		TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, publish, topics[index]);
		TEST_ASSERT_LESS_OR_EQUAL_size_t(
			MOCK_MAX_MSG_LEN - 1u,
			strlen(mock_publishes[publish].message));
		document = cJSON_Parse(mock_publishes[publish].message);
		TEST_ASSERT_NOT_NULL_MESSAGE(document, topics[index]);
		cJSON_Delete(document);
	}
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
		count_publishes_on("homeassistant/light/lamp01/light/config");
	TEST_ASSERT_EQUAL_INT(1, discovery_before);

	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();

	/* A new broker session must be described again: discovery documents are
	 * the only thing Home Assistant knows about the device. */
	TEST_ASSERT_EQUAL_INT(
		2, count_publishes_on("homeassistant/light/lamp01/light/config"));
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

	assert_publish_is_json("homeassistant/light/lamp01/light/config");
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
/* The dimmable light: command flow of the example entity set               */
/* ------------------------------------------------------------------------- */

static void test_set_light_command_switches_the_lamp_on_and_off(void)
{
	int on_index;
	int off_index;

	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	/* What Home Assistant publishes: its own ON/OFF payload on the command
	 * topic of the light. The integration delivers it as an object. */
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light", "ON",
				      strlen("ON"));
	TEST_ASSERT_EQUAL_INT(1, s_lamp.calls);
	TEST_ASSERT_EQUAL_STRING("set_light", s_lamp.last_name);
	TEST_ASSERT_TRUE(s_lamp.on);
	on_index = find_publish("hq/v1/default/lamp01/cmd/set_light/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, on_index);
	TEST_ASSERT_EQUAL_STRING("{\"on\":true,\"brightness\":0}",
				 mock_publishes[on_index].message);

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light",
				      "OFF", strlen("OFF"));
	TEST_ASSERT_EQUAL_INT(2, s_lamp.calls);
	TEST_ASSERT_FALSE(s_lamp.on);
	off_index = find_publish("hq/v1/default/lamp01/cmd/set_light/res",
				 on_index + 1);
	TEST_ASSERT_GREATER_OR_EQUAL(0, off_index);
	TEST_ASSERT_EQUAL_STRING("{\"on\":false,\"brightness\":0}",
				 mock_publishes[off_index].message);
}

static void test_set_light_command_accepts_the_json_document(void)
{
	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	/* A client that publishes the state-document shape directly reaches the
	 * same handler; the adapter must not rewrite an object payload. */
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light",
				      "{\"on\":true}", strlen("{\"on\":true}"));

	TEST_ASSERT_EQUAL_INT(1, s_lamp.calls);
	TEST_ASSERT_TRUE(s_lamp.on);
}

static void test_set_brightness_command_carries_the_brightness(void)
{
	cJSON *response;
	int result_index;

	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	/* The payload of `brightness_command_template`: {"brightness": 42}. */
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_brightness",
				      "{\"brightness\": 42}",
				      strlen("{\"brightness\": 42}"));

	TEST_ASSERT_EQUAL_INT(1, s_lamp.calls);
	TEST_ASSERT_EQUAL_STRING("set_brightness", s_lamp.last_name);
	TEST_ASSERT_EQUAL_INT(42, s_lamp.brightness);
	/* A brightness above zero switches the lamp on (the documented effect of
	 * the command on the state document). */
	TEST_ASSERT_TRUE(s_lamp.on);

	result_index = find_publish(
		"hq/v1/default/lamp01/cmd/set_brightness/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);
	response = cJSON_Parse(mock_publishes[result_index].message);
	TEST_ASSERT_NOT_NULL(response);
	TEST_ASSERT_EQUAL_INT(
		42, cJSON_GetObjectItemCaseSensitive(response, "brightness")
			    ->valueint);
	TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
		response, "on")));
	cJSON_Delete(response);
}

static void test_set_brightness_accepts_the_bounds(void)
{
	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	/* 0 means "off" for Home Assistant and is a valid brightness. */
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_brightness",
				      "{\"brightness\":0}",
				      strlen("{\"brightness\":0}"));
	TEST_ASSERT_EQUAL_INT(0, s_lamp.brightness);
	TEST_ASSERT_FALSE(s_lamp.on);
	TEST_ASSERT_EQUAL_STRING(
		"{\"brightness\":0,\"on\":false}",
		mock_publishes[find_publish(
				   "hq/v1/default/lamp01/cmd/set_brightness/res",
				   0)]
			.message);

	/* The upper bound of the platform range is inclusive. */
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_brightness",
				      "{\"brightness\":100}",
				      strlen("{\"brightness\":100}"));
	TEST_ASSERT_EQUAL_INT(HA_BRIGHTNESS_MAX, s_lamp.brightness);
	TEST_ASSERT_TRUE(s_lamp.on);
}

static void test_out_of_bounds_brightness_is_rejected(void)
{
	static const char *const rejected[] = {
		"{\"brightness\":101}",
		"{\"brightness\":-1}",
		"{\"brightness\":65535}",
	};
	int result_index;
	cJSON *response;

	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	for (size_t index = 0; index < sizeof(rejected) / sizeof(rejected[0]);
	     index++) {
		int publishes_before = mock_publish_count;

		mqtt_app_mock_deliver_message(
			"hq/v1/default/lamp01/cmd/set_brightness", rejected[index],
			strlen(rejected[index]));

		/* The handler owns the range, so the adapter delivers the payload
		 * unchecked and relays the rejection unchanged. */
		TEST_ASSERT_EQUAL_INT((int)index + 1, s_lamp.calls);

		result_index = find_publish(
			"hq/v1/default/lamp01/cmd/set_brightness/res",
			publishes_before);
		TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
			publishes_before, result_index, rejected[index]);

		response = cJSON_Parse(mock_publishes[result_index].message);
		TEST_ASSERT_NOT_NULL(response);
		TEST_ASSERT_TRUE_MESSAGE(
			cJSON_IsString(cJSON_GetObjectItemCaseSensitive(
				response, "error")),
			rejected[index]);
		cJSON_Delete(response);
	}

	/* Nothing was applied: every rejected command left the lamp untouched. */
	TEST_ASSERT_EQUAL_INT(0, s_lamp.brightness);
	TEST_ASSERT_FALSE(s_lamp.on);
}

static void test_brightness_command_without_a_number_is_rejected(void)
{
	int result_index;

	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_brightness",
				      "{\"payload\":\"ON\"}",
				      strlen("{\"payload\":\"ON\"}"));

	result_index = find_publish(
		"hq/v1/default/lamp01/cmd/set_brightness/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);
	TEST_ASSERT_EQUAL_STRING("{\"error\":\"missing brightness\"}",
				 mock_publishes[result_index].message);
}

static void test_both_light_commands_share_one_subscription(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	register_lamp_handler();

	/* The documented command contract of the set: one wildcard subscription
	 * covers the on/off and the brightness command of the light. */
	TEST_ASSERT_EQUAL_INT(1, mock_subscribe_count);
	TEST_ASSERT_EQUAL_STRING(HA_COMMAND_FILTER, mock_subscribes[0].topic);

	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light", "ON",
				      strlen("ON"));
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_brightness",
				      "{\"brightness\":7}",
				      strlen("{\"brightness\":7}"));

	TEST_ASSERT_EQUAL_INT(2, s_lamp.calls);
	TEST_ASSERT_TRUE(s_lamp.on);
	TEST_ASSERT_EQUAL_INT(7, s_lamp.brightness);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_EQUAL_INT(2, status.received_commands);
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
		count_publishes_on("homeassistant/light/lamp01/light/config");
	hq_integration_deinit();

	TEST_ASSERT_TRUE(init_integration());
	/* The new session describes the device again. */
	TEST_ASSERT_EQUAL_INT(
		discovery_before + 1,
		count_publishes_on("homeassistant/light/lamp01/light/config"));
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

	index = find_publish("homeassistant/light/lamp01/light/config", 0);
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
	memset(&s_lamp, 0, sizeof(s_lamp));
}

void tearDown(void)
{
	hq_integration_deinit();
}


/* ---- the entity set belongs to the product ------------------------------ */

static const hq_integration_entity_t k_puzzle_entities[] = {
	{
		.id = "puzzle_state",
		.name = "Puzzle state",
		.kind = HQ_INTEGRATION_ENTITY_SENSOR,
		.state_path = "puzzle.state",
	},
	{
		.id = "solved",
		.name = "Solved",
		.kind = HQ_INTEGRATION_ENTITY_BINARY_SENSOR,
		.state_path = "puzzle.state",
		.on_value = "solved",
		.device_class = "lock",
	},
	{
		.id = "lock",
		.name = "Lock lamp",
		.kind = HQ_INTEGRATION_ENTITY_LIGHT,
		.state_path = "lock.on",
		.command = "set_lock_lamp",
	},
};

static void test_a_product_describes_its_own_entity_set(void)
{
	hq_integration_config_t config = k_config;
	cJSON *document;

	config.entities = k_puzzle_entities;
	config.entity_count = 3;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	/* The platform's own lamp entities are not there... */
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(HA_LIGHT_DISCOVERY_TOPIC));
	TEST_ASSERT_EQUAL_INT(
		0, count_publishes_on("homeassistant/sensor/lamp01/uptime/config"));

	/* ...the product's are, with templates built from its paths. */
	document = discovery_document(
		"homeassistant/sensor/lamp01/puzzle_state/config");
	assert_string_member(document, "value_template",
			     "{{ value_json.puzzle.state }}");
	cJSON_Delete(document);
	document = discovery_document(
		"homeassistant/binary_sensor/lamp01/solved/config");
	assert_string_member(
		document, "value_template",
		"{{ 'ON' if value_json.puzzle.state == 'solved' else 'OFF' }}");
	/* (ha_discovery emits device_class for sensors only, as before.) */
	cJSON_Delete(document);
	document = discovery_document("homeassistant/light/lamp01/lock/config");
	assert_string_member(document, "command_topic",
			     "hq/v1/default/lamp01/cmd/set_lock_lamp");
	assert_string_member(document, "state_topic", HA_STATE_TOPIC);
	/* No level, no colour: no brightness or rgb keys. */
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(
		document, "brightness_command_topic"));
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "rgb_command_topic"));
	cJSON_Delete(document);
}

#ifdef HQ_TEST_GENERATED_ENTITIES
static void test_entities_generated_from_a_contract_are_accepted(void)
{
	hq_integration_config_t config = k_config;
	cJSON *document;

	config.entities = hq_contract_rgb_lamp_integration_entities;
	config.entity_count = HQ_CONTRACT_RGB_LAMP_INTEGRATION_ENTITY_COUNT;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	document = discovery_document("homeassistant/light/lamp01/light/config");
	assert_string_member(document, "state_value_template",
			     "{{ 'ON' if value_json.light.power else 'OFF' }}");
	assert_string_member(document, "brightness_value_template",
			     "{{ value_json.light.brightness }}");
	assert_string_member(document, "command_topic",
			     "hq/v1/default/lamp01/cmd/set_power");
	assert_string_member(document, "brightness_command_topic",
			     "hq/v1/default/lamp01/cmd/set_brightness");
	cJSON_Delete(document);
}
#endif

static void test_a_device_without_entities_publishes_no_discovery(void)
{
	hq_integration_config_t config = k_config;
	hq_integration_status_t status;

	config.entities = NULL;
	config.entity_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(HA_LIGHT_DISCOVERY_TOPIC));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_TRUE(status.initialized);
}

static void test_invalid_entity_descriptors_are_rejected(void)
{
	hq_integration_config_t config = k_config;
	hq_integration_entity_t entity;
	hq_integration_entity_t twins[2];
	hq_integration_status_t status;

	config.entities = &entity;
	config.entity_count = 1;

#define REJECTS(MUTATION)                                                     \
	do {                                                                   \
		entity = k_puzzle_entities[2];                                 \
		MUTATION;                                                      \
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,     \
				      hq_integration_init(&config));           \
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,                       \
				      hq_integration_status(&status));         \
		TEST_ASSERT_FALSE(status.initialized);                         \
	} while (0)

	REJECTS(entity.id = NULL);
	REJECTS(entity.id = "Has Upper");
	REJECTS(entity.id = "a/b");
	REJECTS(entity.name = "");
	REJECTS(entity.state_path = NULL);
	REJECTS(entity.state_path = "a..b");
	REJECTS(entity.state_path = ".a");
	REJECTS(entity.state_path = "a b");
	REJECTS(entity.kind = (hq_integration_entity_kind_t)99);
	REJECTS(entity.command = NULL); /* a light needs its on/off command */
	REJECTS(entity.command = "set/light");
	/* The level triple is all or nothing, and bounded. */
	REJECTS(entity.level_path = "lock.level");
	REJECTS(entity.level_path = "lock.level";
		entity.level_command = "set_level");
	REJECTS(entity.level_path = "lock.level";
		entity.level_command = "set_level"; entity.level_max = 0);
	REJECTS(entity.level_path = "lock.level";
		entity.level_command = "set_level"; entity.level_max = 70000);
	/* The colour pair too. */
	REJECTS(entity.color_path = "lock.rgb");
	REJECTS(entity.color_command = "set_color");
	/* Members Home Assistant would read as attributes, not as keys, and
	 * segments that are not a valid Jinja name. */
	REJECTS(entity.state_path = "values");
	REJECTS(entity.state_path = "stats.items");
	REJECTS(entity.state_path = "sensor.1st");
	/* A command name serves one purpose. */
	REJECTS(entity.level_path = "lock.level";
		entity.level_command = entity.command; entity.level_max = 10);
	/* A binary sensor needs an on value that fits a template literal. */
	REJECTS(entity = k_puzzle_entities[1]; entity.on_value = NULL);
	REJECTS(entity = k_puzzle_entities[1]; entity.on_value = "it's");
	REJECTS(entity = k_puzzle_entities[1]; entity.on_value = "a}}b");
#undef REJECTS

	/* Two entities may not share a command. */
	twins[0] = k_puzzle_entities[2];
	twins[1] = k_puzzle_entities[2];
	twins[1].id = "lock2";
	config.entities = twins;
	config.entity_count = 2;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* More than the bound, or a count without an array. */
	config.entity_count = HQ_INTEGRATION_ENTITIES_MAX + 1u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));
	config.entities = NULL;
	config.entity_count = 1;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* Two entities with one id. */
	twins[0] = k_puzzle_entities[0];
	twins[1] = k_puzzle_entities[0];
	config.entities = twins;
	config.entity_count = 2;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* After all those refusals a valid configuration still starts. */
	config.entities = k_puzzle_entities;
	config.entity_count = 3;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
}

/* ------------------------------------------------------------------------- */
/* Child devices behind the gateway (ARCH-22)                                */
/* ------------------------------------------------------------------------- */

static struct {
	int calls;
	char device_id[48];
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1];
} s_child_recorder;

static hq_integration_command_result_t
record_child_command(const char *device_id,
		     const hq_integration_command_t *command, char *response,
		     size_t response_size, void *user_data)
{
	(void)response;
	(void)response_size;
	(void)user_data;
	s_child_recorder.calls++;
	snprintf(s_child_recorder.device_id, sizeof(s_child_recorder.device_id),
		 "%s", device_id);
	snprintf(s_child_recorder.name, sizeof(s_child_recorder.name), "%s",
		 command->name);
	return HQ_INTEGRATION_COMMAND_ACCEPTED;
}

static const hq_integration_entity_t k_node_entities[] = {
	{ .id = "state", .name = "State",
	  .kind = HQ_INTEGRATION_ENTITY_SENSOR, .state_path = "state" },
	{ .id = "lock", .name = "Lock", .kind = HQ_INTEGRATION_ENTITY_LIGHT,
	  .state_path = "lock.on", .command = "set_lock" },
};

static void test_a_child_is_its_own_device_behind_the_gateway(void)
{
	hq_integration_child_t child = { .id = "node_a", .name = "Node A",
					 .entities = k_node_entities,
					 .entity_count = 2 };
	cJSON *document;
	cJSON *device;
	cJSON *via;
	int availability;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));

	document = discovery_document("homeassistant/sensor/node_a/state/config");
	assert_string_member(document, "state_topic",
			     "hq/v1/default/node_a/state");
	assert_string_member(document, "availability_topic",
			     "hq/v1/default/node_a/availability");
	device = cJSON_GetObjectItemCaseSensitive(document, "device");
	via = cJSON_GetObjectItemCaseSensitive(device, "via_device");
	TEST_ASSERT_NOT_NULL(via);
	TEST_ASSERT_EQUAL_STRING("lamp01", via->valuestring);
	cJSON_Delete(document);

	/* A child starts offline until the fieldbus says otherwise. */
	availability = find_publish("hq/v1/default/node_a/availability", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, availability);
	TEST_ASSERT_EQUAL_STRING("offline", mock_publishes[availability].message);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_set_child_online("node_a", true));
	availability = find_publish("hq/v1/default/node_a/availability",
				    availability + 1);
	TEST_ASSERT_GREATER_OR_EQUAL(0, availability);
	TEST_ASSERT_EQUAL_STRING("online", mock_publishes[availability].message);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state("node_a", "{\"state\":\"idle\"}"));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish("hq/v1/default/node_a/state", 0));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_child_state("nobody", "{}"));
}

static void test_child_commands_are_routed_by_device(void)
{
	hq_integration_child_t child = { .id = "node_a", .name = "Node A",
					 .entities = k_node_entities,
					 .entity_count = 2 };
	int result_index;

	TEST_ASSERT_TRUE(init_integration());
	s_recorder.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_recorder.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_recorder));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command, NULL));
	memset(&s_child_recorder, 0, sizeof(s_child_recorder));

	/* One subscription per device, all on the one session. */
	TEST_ASSERT_EQUAL_INT(2, mock_subscribe_count);

	mqtt_app_mock_deliver_message("hq/v1/default/node_a/cmd/set_lock",
				      "{\"on\":true}", strlen("{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(1, s_child_recorder.calls);
	TEST_ASSERT_EQUAL_STRING("node_a", s_child_recorder.device_id);
	TEST_ASSERT_EQUAL_STRING("set_lock", s_child_recorder.name);
	result_index = find_publish("hq/v1/default/node_a/cmd/set_lock/res", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, result_index);

	/* The gateway's own commands still reach the gateway handler. */
	s_recorder.calls = 0;
	mqtt_app_mock_deliver_message("hq/v1/default/lamp01/cmd/set_light",
				      "{\"on\":true}", strlen("{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(1, s_recorder.calls);
	TEST_ASSERT_EQUAL_INT(1, s_child_recorder.calls);
}

static void test_children_are_announced_again_after_a_reconnect(void)
{
	hq_integration_child_t child = { .id = "node_a", .name = "Node A",
					 .entities = k_node_entities,
					 .entity_count = 2 };

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_set_child_online("node_a", true));
	mock_publish_count = 0;
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();
	/* The children are announced from the application thread, on its next
	 * call (the transport queue is too small for a burst on connect). */
	TEST_ASSERT_EQUAL_INT(
		0, count_publishes_on("homeassistant/sensor/node_a/state/config"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_set_child_online("node_a", true));
	TEST_ASSERT_EQUAL_INT(
		1, count_publishes_on("homeassistant/sensor/node_a/state/config"));
	{
		int index = find_publish("hq/v1/default/node_a/availability", 0);

		TEST_ASSERT_GREATER_OR_EQUAL(0, index);
		TEST_ASSERT_EQUAL_STRING("online", mock_publishes[index].message);
	}
}

static void test_child_registration_is_validated_and_bounded(void)
{
	hq_integration_child_t child = { .id = "node_a", .name = "Node A",
					 .entities = k_node_entities,
					 .entity_count = 2 };
	hq_integration_child_t other;
	char id[16];

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_add_child(&child));
	TEST_ASSERT_TRUE(init_integration());

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(NULL));
	other = child;
	other.id = "lamp01"; /* the gateway's own id */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));
	other.id = "Bad Id";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));
	other = child;
	other.name = "";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&child)); /* duplicate */

	for (unsigned i = 1; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		snprintf(id, sizeof(id), "node_%u", i);
		other = child;
		other.id = id;
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
				      hq_integration_add_child(&other));
	}
	other.id = "one_too_many";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      hq_integration_add_child(&other));

	/* Home Assistant's unique id "<device>_<entity>" must stay unique. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child("node_1"));
	{
		static const hq_integration_entity_t clash[] = {
			{ .id = "x_state", .name = "S",
			  .kind = HQ_INTEGRATION_ENTITY_SENSOR,
			  .state_path = "s" },
		};
		static const hq_integration_entity_t plain[] = {
			{ .id = "state", .name = "S",
			  .kind = HQ_INTEGRATION_ENTITY_SENSOR,
			  .state_path = "s" },
		};
		hq_integration_child_t first = { .id = "node_x", .name = "X",
						 .entities = plain,
						 .entity_count = 1 };
		hq_integration_child_t second = { .id = "node", .name = "Y",
						  .entities = clash,
						  .entity_count = 1 };

		/* node_x + state == node + x_state == "node_x_state" */
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
				      hq_integration_add_child(&first));
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
				      hq_integration_add_child(&second));
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
				      hq_integration_remove_child("node_x"));
	}

	/* Removing one frees the slot, and clears its discovery. */
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child("node_a"));
	TEST_ASSERT_EQUAL_INT(
		1, count_publishes_on("homeassistant/sensor/node_a/state/config"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&other));
}


static void record_heartbeat(uint64_t ts_ms, uint32_t seq, void *user_data)
{
	(void)ts_ms;
	(void)seq;
	(void)user_data;
}

static void test_events_and_controller_heartbeat_are_unsupported(void)
{
	TEST_ASSERT_TRUE(init_integration());

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_UNSUPPORTED,
			      hq_integration_publish_event("light", "state_changed",
							   "{}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_UNSUPPORTED,
		hq_integration_publish_child_event("node_a", "lock", "unlocked",
						   "{}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_UNSUPPORTED,
		hq_integration_on_controller_heartbeat(record_heartbeat, NULL));
}


int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_init_rejects_an_incomplete_configuration);
	RUN_TEST(test_init_rejects_an_unsupported_endpoint);
	RUN_TEST(test_mqtts_without_a_ca_is_rejected);
	RUN_TEST(test_tls_material_on_a_plaintext_endpoint_is_rejected);
	RUN_TEST(test_mqtts_with_half_a_client_identity_is_rejected);
	RUN_TEST(test_mqtts_init_applies_a_verified_transport);
	RUN_TEST(test_mqtts_without_client_identity_is_a_verified_session);
	RUN_TEST(test_mqtt_init_keeps_the_tls_material_of_a_previous_apply);
	RUN_TEST(test_mqtt_init_does_not_touch_the_verified_apply);
	RUN_TEST(test_init_publishes_discovery_for_the_entity_set);
	RUN_TEST(test_every_entity_carries_the_shared_contract_keys);
	RUN_TEST(test_discovery_document_describes_the_contract_topics);
	RUN_TEST(test_light_document_discovers_the_brightness);
	RUN_TEST(test_rgb_light_document_discovers_the_colour);
	RUN_TEST(test_rgb_light_does_not_leak_into_the_next_session);
	RUN_TEST(test_a_product_describes_its_own_entity_set);
#ifdef HQ_TEST_GENERATED_ENTITIES
	RUN_TEST(test_entities_generated_from_a_contract_are_accepted);
#endif
	RUN_TEST(test_a_device_without_entities_publishes_no_discovery);
	RUN_TEST(test_a_child_is_its_own_device_behind_the_gateway);
	RUN_TEST(test_child_commands_are_routed_by_device);
	RUN_TEST(test_children_are_announced_again_after_a_reconnect);
	RUN_TEST(test_child_registration_is_validated_and_bounded);
	RUN_TEST(test_events_and_controller_heartbeat_are_unsupported);
	RUN_TEST(test_invalid_entity_descriptors_are_rejected);
	RUN_TEST(test_set_color_command_is_delivered_with_the_colour);
	RUN_TEST(test_discovery_documents_fit_the_transport_limit);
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
	RUN_TEST(test_set_light_command_switches_the_lamp_on_and_off);
	RUN_TEST(test_set_light_command_accepts_the_json_document);
	RUN_TEST(test_set_brightness_command_carries_the_brightness);
	RUN_TEST(test_set_brightness_accepts_the_bounds);
	RUN_TEST(test_out_of_bounds_brightness_is_rejected);
	RUN_TEST(test_brightness_command_without_a_number_is_rejected);
	RUN_TEST(test_both_light_commands_share_one_subscription);
	RUN_TEST(test_deinit_publishes_offline_and_releases_the_transport);
	RUN_TEST(test_deinit_is_idempotent);
	RUN_TEST(test_reinit_after_deinit_starts_a_new_session);
	RUN_TEST(test_init_registers_the_availability_will);
	RUN_TEST(test_will_matches_the_discovery_availability_configuration);
	RUN_TEST(test_deinit_publishes_offline_itself_and_clears_the_will);
	return UNITY_END();
}
