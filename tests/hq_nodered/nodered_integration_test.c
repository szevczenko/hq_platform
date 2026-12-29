/*
 * hq_nodered integration tests.
 *
 * The suite drives the integration contract (hq_integration.h) implemented by
 * nodered_integration.c against the mqtt_app.h double of the test tree, so the
 * behaviour of the Node-RED bridge is verified without a broker:
 *
 *   - init validates the configuration (endpoint, ids, meta entities), registers
 *     the availability last will before the session starts and connects,
 *   - every connect publishes `meta` (retained), then `availability` = `online`
 *     (retained), then the last state document (retained),
 *   - publish_state wraps the caller's document into the state_payload envelope
 *     of the hq/v1 contract and publishes it retained on
 *     hq/v1/<site>/<id>/state,
 *   - deinit publishes `offline`, releases the transport and clears the will,
 *   - status reports READY once the meta document of the session is published,
 *   - a command is validated, rejected when it expired, answered from the
 *     idempotency window when it is a duplicate, and otherwise delivered to
 *     the handler and answered on `.../cmd/<name>/res`,
 *   - an event is published as an event_payload (QoS 1, not retained) with a
 *     monotonic `seq` and an `event_id` of `<boot id>-<seq>`,
 *   - a health document is published as a health_payload (QoS 0, not retained)
 *     every CONFIG_HQ_NODERED_HEALTH_PERIOD_S seconds, with the uptime, the
 *     reconnect count and - on a platform that reports one - the free heap.
 *
 * The event and health documents are compared against the member sets of the
 * payload schemas of contracts/mqtt.asyncapi.yaml (`additionalProperties:
 * false`), so a member the contract does not name fails the suite here as well
 * as the contract gate. They are also built whole or not at all: an allocation
 * the builder cannot make is run out of memory here, and the event publication
 * is then refused, with nothing on the wire and no sequence number spent. The
 * documents themselves are validated against the schema by
 * tests/tools/test_codegen.py, which reads them from `--dump-payloads <dir>`.
 *
 * Child devices are driven through the same contract: a child has its own
 * retained meta (with `via` = gateway id), availability, state and event
 * topics, is announced again after a reconnect, and every child command
 * arrives through the subscription of that child.
 *
 * The wall clock and the uptime are injected (nodered_integration_set_uptime_source(),
 * nodered_integration_note_controller_heartbeat()), so the expiry of a command
 * is asserted against a time the test chose.
 *
 * The wire behaviour of the whole flow against a real broker is covered by
 * nodered_broker_test.c.
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "hq_integration.h"
#include <stdatomic.h>

#include "mqtt_app.h"
#include "mqtt_app_mock.h"
#include "mqtt_config.h"
#include "osal_task.h"
#include "osal_timer.h"

#include "unity.h"

/* ------------------------------------------------------------------------- */
/* Fixtures and helpers                                                       */
/* ------------------------------------------------------------------------- */

/* The timer callbacks of the bridge are wrapped (-Wl,--wrap) to observe that
 * they return. */
typedef struct {
	void (*callback)(osal_timer_id_t);
	atomic_uint left;
} timer_probe_t;

static timer_probe_t s_retry_probe;
static timer_probe_t s_health_probe;

static void retry_probe_callback(osal_timer_id_t timer_id)
{
	s_retry_probe.callback(timer_id);
	atomic_fetch_add(&s_retry_probe.left, 1u);
}

static void health_probe_callback(osal_timer_id_t timer_id)
{
	s_health_probe.callback(timer_id);
	atomic_fetch_add(&s_health_probe.left, 1u);
}

osal_status_t __real_osal_timer_create(osal_timer_id_t *timer_id,
				       const char *name, uint32_t period_ms,
				       bool auto_reload,
				       void (*callback)(osal_timer_id_t),
				       void *callback_arg,
				       osal_stackptr_t stack_pointer,
				       size_t stack_size);
osal_status_t __wrap_osal_timer_create(osal_timer_id_t *timer_id,
				       const char *name, uint32_t period_ms,
				       bool auto_reload,
				       void (*callback)(osal_timer_id_t),
				       void *callback_arg,
				       osal_stackptr_t stack_pointer,
				       size_t stack_size);

osal_status_t __wrap_osal_timer_create(osal_timer_id_t *timer_id,
				       const char *name, uint32_t period_ms,
				       bool auto_reload,
				       void (*callback)(osal_timer_id_t),
				       void *callback_arg,
				       osal_stackptr_t stack_pointer,
				       size_t stack_size)
{
	if (strcmp(name, "nodered_pending") == 0) {
		s_retry_probe.callback = callback;
		callback = retry_probe_callback;
	} else if (strcmp(name, "nodered_health") == 0) {
		s_health_probe.callback = callback;
		callback = health_probe_callback;
	}
	return __real_osal_timer_create(timer_id, name, period_ms, auto_reload,
					callback, callback_arg, stack_pointer,
					stack_size);
}

#define NODERED_DEVICE_ID "multiio01"
#define NODERED_DEFAULT_SITE "default"
#define NODERED_META_TOPIC \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/meta"
#define NODERED_AVAILABILITY_TOPIC \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/availability"
#define NODERED_STATE_TOPIC \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/state"
#define NODERED_EVENT_TOPIC \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/event"
#define NODERED_HEALTH_TOPIC \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/health"
#define NODERED_COMMAND_FILTER \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/cmd/+"
#define NODERED_COMMAND_TOPIC(name)                                     \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID "/cmd/" name
#define NODERED_COMMAND_RESULT_TOPIC(name) \
	NODERED_COMMAND_TOPIC(name) "/res"

#define NODERED_ROOM_ID "room1"
#define NODERED_HEARTBEAT_TOPIC \
	"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_ROOM_ID "/gm/heartbeat"

#define NODERED_DEVICE_TYPE "er_multi_io"
#define NODERED_CONTRACT_REV "3f9c1a02"
#define NODERED_FW_VERSION "0.4.0"
#define NODERED_DEVICE_NAME "Multi I/O node"
#define NODERED_META_ENTITIES                                               \
	"[{\"id\":\"out1\",\"type\":\"output\",\"name\":\"Output 1\"},"    \
	"{\"id\":\"in1\",\"type\":\"input\",\"name\":\"Input 1\"}]"

/* The state document of the reference multi I/O device: the entity instances
 * keyed by their contract identifier. */
#define NODERED_STATE_DOCUMENT                                              \
	"{\"out1\":{\"on\":true,\"level\":42},\"in1\":{\"active\":false}}"

/* The adapter caps its state_payload envelope by both the public state bound
 * plus the envelope and the transport message bound. */
#if CONFIG_MQTT_APP_MESSAGE_MAX_LEN < \
	(HQ_INTEGRATION_STATE_MAX_BYTES + 128u)
#define TEST_STATE_PAYLOAD_MAX_BYTES CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#else
#define TEST_STATE_PAYLOAD_MAX_BYTES \
	(HQ_INTEGRATION_STATE_MAX_BYTES + 128u)
#endif

static const hq_integration_config_t k_config = {
	.endpoint = "mqtt://broker.local:1883",
	.integration_id = NODERED_DEVICE_ID,
	.credential = "secret",
	.device_name = NODERED_DEVICE_NAME,
	.device_type = NODERED_DEVICE_TYPE,
	.contract_rev = NODERED_CONTRACT_REV,
	.fw_version = NODERED_FW_VERSION,
	.meta_entities_json = NODERED_META_ENTITIES,
};

/** Index of the first publication on @p topic at or after @p start, or -1.
 *
 * The publication log is read through the locked accessors of the mock. */
static int find_publish(const char *topic, int start)
{
	mock_publish_record_t record;
	int count = mqtt_app_mock_publish_count();

	for (int index = start; index < count; index++) {
		if (!mqtt_app_mock_publish_at(index, &record)) {
			break;
		}
		if (strcmp(record.topic, topic) == 0) {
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

/** Parse the payload of the first publication on @p topic; the caller deletes
 * the document. */
static cJSON *published_document(const char *topic)
{
	mock_publish_record_t record;
	int index = find_publish(topic, 0);
	cJSON *document;

	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index, topic);
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_mock_publish_at(index, &record), topic);
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL_MESSAGE(document, record.message);

	return document;
}

/** Assert the string member @p key of @p document equals @p expected. */
static void assert_string_member(const cJSON *document, const char *key,
				 const char *expected)
{
	const cJSON *member = cJSON_GetObjectItemCaseSensitive(document, key);

	TEST_ASSERT_TRUE_MESSAGE(cJSON_IsString(member), key);
	TEST_ASSERT_EQUAL_STRING(expected, member->valuestring);
}

/** Assert that @p key is an integer member of @p document equal to @p expected. */
static void assert_number_member(const cJSON *document, const char *key,
				 long long expected)
{
	const cJSON *member = cJSON_GetObjectItemCaseSensitive(document, key);

	TEST_ASSERT_TRUE_MESSAGE(cJSON_IsNumber(member), key);
	TEST_ASSERT_EQUAL_INT64_MESSAGE(expected, (int64_t)member->valuedouble,
					key);
}

/**
 * Assert that @p document carries no member the schema of its payload does not
 * name.
 *
 * Every payload schema of contracts/mqtt.asyncapi.yaml declares its members
 * explicitly and refuses any other (`additionalProperties: false`), so a member
 * outside @p allowed is a document the contract rejects.
 */
static void assert_members_are_known(const cJSON *document,
				     const char *const *allowed,
				     size_t allowed_count)
{
	const cJSON *member;

	for (member = document->child; member != NULL; member = member->next) {
		bool known = false;

		for (size_t index = 0; index < allowed_count; index++) {
			if (strcmp(member->string, allowed[index]) == 0) {
				known = true;
				break;
			}
		}

		TEST_ASSERT_TRUE_MESSAGE(known, member->string);
	}
}

/** Assert that @p document carries every member of @p required. */
static void assert_members_present(const cJSON *document,
				   const char *const *required,
				   size_t required_count)
{
	for (size_t index = 0; index < required_count; index++) {
		TEST_ASSERT_TRUE_MESSAGE(
			cJSON_GetObjectItemCaseSensitive(document,
							required[index]) != NULL,
			required[index]);
	}
}

static bool init_integration(void)
{
	return hq_integration_init(&k_config) == HQ_INTEGRATION_OK;
}

/** Status of the integration. */
static hq_integration_status_t status_snapshot(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	return status;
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
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(0, mock_deinit_count);
}

static void test_init_rejects_an_unsupported_endpoint(void)
{
	hq_integration_config_t config = k_config;

	/* A ThingsBoard HTTP endpoint is not a broker URI of this bridge. */
	config.endpoint = "https://thingsboard.local";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.endpoint = "broker.local:1883";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* TLS and per-device certificates are outside the POC: an mqtts://
	 * endpoint is refused instead of being negotiated unverified. */
	config = k_config;
	config.endpoint = "mqtts://broker.local:8883";
	config.ca_path = "/cert/test_ca.pem";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_FALSE(status_snapshot().initialized);
}

static void test_tls_material_on_a_plaintext_endpoint_is_rejected(void)
{
	hq_integration_config_t config;

	config = k_config;
	config.ca_path = "/cert/test_ca.pem";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.client_cert_path = "/cert/test_client.crt";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.client_key_path = "/cert/test_client.key";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
}

static void test_init_rejects_an_unusable_topic_id(void)
{
	hq_integration_config_t config = k_config;

	/* A space or a wildcard in the id would change the meaning of every topic
	 * the bridge publishes. */
	config.integration_id = "Multi I/O";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.integration_id = "multi+";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.site_id = "site/room";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_FALSE(status_snapshot().initialized);
}

static void test_init_rejects_malformed_meta_entities(void)
{
	hq_integration_config_t config = k_config;

	config.meta_entities_json = "{\"out1\":{\"type\":\"output\"}}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config.meta_entities_json = "not json";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* Trailing content after the array is not part of the document. */
	config.meta_entities_json = "[] garbage";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
}

static void test_init_registers_the_availability_will(void)
{
	TEST_ASSERT_TRUE(init_integration());

	/* The will is the unclean half of the availability contract: `offline`,
	 * retained, on the availability topic of the device. */
	TEST_ASSERT_EQUAL_STRING(NODERED_AVAILABILITY_TOPIC, mock_will.topic);
	TEST_ASSERT_EQUAL_STRING("offline", mock_will.payload);
	TEST_ASSERT_EQUAL_INT(1, mock_will.qos);
	TEST_ASSERT_TRUE(mock_will.retain);
	TEST_ASSERT_TRUE(mock_will.active);

	/* It is a CONNECT property, so it was registered before the session
	 * started. */
	TEST_ASSERT_TRUE(mock_will_at_init.active);
	TEST_ASSERT_EQUAL_STRING(NODERED_AVAILABILITY_TOPIC,
				 mock_will_at_init.topic);
}

static void test_init_rejects_an_unrepresentable_transport_string(void)
{
	char endpoint[MQTT_CONFIG_STR_SIZE + 1u];
	char credential[MQTT_CONFIG_STR_SIZE + 1u];
	hq_integration_config_t config = k_config;

	/* MQTT_CONFIG_STR_SIZE includes the NUL: the last representable value is
	 * one character shorter. */
	memset(endpoint, 'a', MQTT_CONFIG_STR_SIZE);
	endpoint[MQTT_CONFIG_STR_SIZE] = '\0';
	memcpy(endpoint, "mqtt://", strlen("mqtt://"));
	config.endpoint = endpoint;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	memset(credential, 'p', MQTT_CONFIG_STR_SIZE);
	credential[MQTT_CONFIG_STR_SIZE] = '\0';
	config = k_config;
	config.credential = credential;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_FALSE(status_snapshot().initialized);
}

static void test_init_keeps_a_maximum_length_transport_string(void)
{
	char endpoint[MQTT_CONFIG_STR_SIZE];
	char credential[MQTT_CONFIG_STR_SIZE];
	hq_integration_config_t config = k_config;

	memset(endpoint, 'a', sizeof(endpoint) - 1u);
	endpoint[sizeof(endpoint) - 1u] = '\0';
	memcpy(endpoint, "mqtt://", strlen("mqtt://"));
	memset(credential, 'p', sizeof(credential) - 1u);
	credential[sizeof(credential) - 1u] = '\0';

	config.endpoint = endpoint;
	config.credential = credential;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	/* The transport received the full value, not a truncated prefix. */
	TEST_ASSERT_EQUAL_STRING(
		endpoint, mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS));
	TEST_ASSERT_EQUAL_STRING(
		NODERED_DEVICE_ID,
		mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING(
		credential, mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
}

static void test_blank_credential_selects_an_unauthenticated_session(void)
{
	hq_integration_config_t config = k_config;

	config.credential = "";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_STRING(
		"", mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING(
		"", mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
	hq_integration_deinit();

	mqtt_app_mock_reset();
	config.credential = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_STRING(
		"", mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING(
		"", mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
	hq_integration_deinit();

	mqtt_app_mock_reset();
	config.credential = "secret";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_STRING(
		NODERED_DEVICE_ID,
		mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING(
		"secret", mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
}

static void test_init_fails_when_the_availability_will_is_rejected(void)
{
	hq_integration_status_t status;

	mqtt_app_mock_set_will_failure(true);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_integration_init(&k_config));

	/* Without the will an unclean loss of the session would leave the device
	 * online forever, so the session is never started and the integration
	 * reports neither initialized nor READY. */
	status = status_snapshot();
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);
	TEST_ASSERT_FALSE(mock_connected);
	TEST_ASSERT_FALSE(mock_will.active);
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(0, mock_deinit_count);

	/* The callbacks of the abandoned init are gone too: a transport event
	 * cannot publish for an integration that failed to start. */
	mqtt_app_mock_simulate_connect();
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status_snapshot().connection);

	mqtt_app_mock_reset();
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_CONNECTION_READY,
		status_snapshot().connection);
}

/* ------------------------------------------------------------------------- */
/* connect: meta and availability                                            */
/* ------------------------------------------------------------------------- */

static void test_connect_publishes_meta_then_availability(void)
{
	TEST_ASSERT_TRUE(init_integration());

	/* Two publications, in the order a consumer needs them: what the device is
	 * (`meta`) before what it says (`availability`). */
	TEST_ASSERT_EQUAL_INT(2, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(NODERED_META_TOPIC, mock_publishes[0].topic);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[0].qos);
	TEST_ASSERT_TRUE(mock_publishes[0].retain);
	TEST_ASSERT_EQUAL_STRING(NODERED_AVAILABILITY_TOPIC,
				 mock_publishes[1].topic);
	TEST_ASSERT_EQUAL_STRING("online", mock_publishes[1].message);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[1].qos);
	TEST_ASSERT_TRUE(mock_publishes[1].retain);
}

static void test_meta_payload_describes_the_device_contract(void)
{
	cJSON *document;
	cJSON *entities;
	cJSON *first;

	TEST_ASSERT_TRUE(init_integration());

	document = published_document(NODERED_META_TOPIC);
	TEST_ASSERT_EQUAL_INT(
		1, cJSON_GetObjectItemCaseSensitive(document, "v")->valueint);
	assert_string_member(document, "device_type", NODERED_DEVICE_TYPE);
	assert_string_member(document, "contract_rev", NODERED_CONTRACT_REV);
	assert_string_member(document, "fw_version", NODERED_FW_VERSION);
	assert_string_member(document, "name", NODERED_DEVICE_NAME);
	/* The device talks to the broker itself: no `via`. */
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "via"));

	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsArray(entities));
	TEST_ASSERT_EQUAL_INT(2, cJSON_GetArraySize(entities));
	first = cJSON_GetArrayItem(entities, 0);
	assert_string_member(first, "id", "out1");
	assert_string_member(first, "type", "output");
	assert_string_member(first, "name", "Output 1");
	cJSON_Delete(document);
}

static void
test_a_device_without_a_contract_description_still_has_a_meta(void)
{
	hq_integration_config_t config = k_config;
	cJSON *document;
	cJSON *entities;

	config.device_name = NULL;
	config.device_type = NULL;
	config.contract_rev = NULL;
	config.fw_version = NULL;
	config.meta_entities_json = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	document = published_document(NODERED_META_TOPIC);
	assert_string_member(document, "name", NODERED_DEVICE_ID);
	assert_string_member(document, "device_type", "");
	assert_string_member(document, "contract_rev", "");
	assert_string_member(document, "fw_version", "");
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsArray(entities));
	TEST_ASSERT_EQUAL_INT(0, cJSON_GetArraySize(entities));
	cJSON_Delete(document);
}

static void test_site_id_namespaces_the_topics(void)
{
	hq_integration_config_t config = k_config;

	config.site_id = "room1";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	TEST_ASSERT_EQUAL_STRING("hq/v1/room1/" NODERED_DEVICE_ID "/meta",
				 mock_publishes[0].topic);
	TEST_ASSERT_EQUAL_STRING("hq/v1/room1/" NODERED_DEVICE_ID "/availability",
				 mock_will.topic);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish("hq/v1/room1/" NODERED_DEVICE_ID "/state", 0));
}

/* ------------------------------------------------------------------------- */
/* status                                                                    */
/* ------------------------------------------------------------------------- */

static void test_status_is_offline_before_init(void)
{
	hq_integration_status_t status = status_snapshot();

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);
	TEST_ASSERT_FALSE(status.initialized);
	TEST_ASSERT_FALSE(status.command_handler_set);
	TEST_ASSERT_EQUAL_INT(0, status.last_error);
	TEST_ASSERT_EQUAL_INT(0, status.published_states);
	TEST_ASSERT_EQUAL_INT(0, status.received_commands);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_status(NULL));
}

static void test_status_is_ready_once_the_meta_document_is_published(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());

	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status.connection);
	TEST_ASSERT_TRUE(status.initialized);
	TEST_ASSERT_EQUAL_INT(0, status.last_error);

	/* A lost session is not ready: the announcements of the next connect have
	 * not been sent yet. */
	mqtt_app_mock_simulate_remote_disconnect();
	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_CONNECTING,
			      status.connection);
	TEST_ASSERT_TRUE(status.initialized);

	mqtt_app_mock_simulate_connect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status_snapshot().connection);
}

static void test_a_failed_connect_is_not_ready(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect_failure(
		MQTT_CONNECT_FAILURE_REASON_AUTH_REJECTED);

	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_CONNECTING,
			      status.connection);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT, status.last_error);
}

/* ------------------------------------------------------------------------- */
/* publish_state: the state_payload envelope                                 */
/* ------------------------------------------------------------------------- */

static void test_publish_state_wraps_the_document_in_the_envelope(void)
{
	hq_integration_status_t status;
	cJSON *document;
	cJSON *entities;
	cJSON *member;
	const char *ts;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(NODERED_STATE_TOPIC));
	TEST_ASSERT_TRUE(mock_publishes[0].retain);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[0].qos);

	/* `ts` is an integer of the contract, not a fractional number. */
	ts = strstr(mock_publishes[0].message, "\"ts\":");
	TEST_ASSERT_NOT_NULL(ts);
	ts += strlen("\"ts\":");
	TEST_ASSERT_TRUE_MESSAGE(ts[0] >= '0' && ts[0] <= '9', ts);
	while (*ts >= '0' && *ts <= '9') {
		ts++;
	}
	TEST_ASSERT_EQUAL_CHAR_MESSAGE(',', *ts, ts);

	document = published_document(NODERED_STATE_TOPIC);
	TEST_ASSERT_EQUAL_INT(
		1, cJSON_GetObjectItemCaseSensitive(document, "v")->valueint);
	TEST_ASSERT_TRUE(cJSON_IsNumber(
		cJSON_GetObjectItemCaseSensitive(document, "ts")));
	TEST_ASSERT_TRUE(cJSON_IsFalse(
		cJSON_GetObjectItemCaseSensitive(document, "failsafe")));
	/* No params member when the caller's document carries none. */
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "params"));

	/* The caller's document is the `entities` object of the envelope. */
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsObject(entities));
	TEST_ASSERT_EQUAL_INT(2, cJSON_GetArraySize(entities));
	member = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(entities, "out1"), "on");
	TEST_ASSERT_TRUE(cJSON_IsTrue(member));
	member = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(entities, "out1"), "level");
	TEST_ASSERT_EQUAL_INT(42, member->valueint);
	member = cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(entities, "in1"), "active");
	TEST_ASSERT_TRUE(cJSON_IsFalse(member));
	cJSON_Delete(document);

	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(1, status.published_states);
	TEST_ASSERT_EQUAL_INT(0, status.last_error);
}

static void test_publish_state_lifts_failsafe_and_params(void)
{
	cJSON *document;
	cJSON *entities;
	cJSON *params;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_state(
			"{\"failsafe\":true,\"params\":{\"out1.failsafe\":\"on\","
			"\"debounce_ms\":20},\"out1\":{\"on\":false}}"));

	document = published_document(NODERED_STATE_TOPIC);
	TEST_ASSERT_TRUE(cJSON_IsTrue(
		cJSON_GetObjectItemCaseSensitive(document, "failsafe")));
	params = cJSON_GetObjectItemCaseSensitive(document, "params");
	TEST_ASSERT_TRUE(cJSON_IsObject(params));
	assert_string_member(params, "out1.failsafe", "on");
	TEST_ASSERT_EQUAL_INT(
		20,
		cJSON_GetObjectItemCaseSensitive(params, "debounce_ms")->valueint);

	/* Both device-wide members left the entities object. */
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsObject(entities));
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(entities));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(entities, "failsafe"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(entities, "params"));
	TEST_ASSERT_TRUE(cJSON_IsObject(
		cJSON_GetObjectItemCaseSensitive(entities, "out1")));
	cJSON_Delete(document);
}

static void test_publish_state_lifts_gateway_node_members(void)
{
	cJSON *document;
	cJSON *rejected;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_state(
			"{\"out1\":{\"on\":false},\"rejected_nodes\":[9],"
			"\"oversize_state_nodes\":1}"));

	document = published_document(NODERED_STATE_TOPIC);
	rejected = cJSON_GetObjectItemCaseSensitive(document, "rejected_nodes");
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(rejected));
	TEST_ASSERT_EQUAL_INT(9, cJSON_GetArrayItem(rejected, 0)->valueint);
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetObjectItemCaseSensitive(
					 document, "oversize_state_nodes")
					 ->valueint);
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(
					 cJSON_GetObjectItemCaseSensitive(
						 document, "entities")));
	cJSON_Delete(document);
}

static void test_publish_state_rejects_an_invalid_document(void)
{
	static const char *const rejected[] = {
		"not json",
		"[]",
		"42",
		"\"out1\"",
		"{\"failsafe\":\"yes\",\"out1\":{\"on\":true}}",
		"{\"params\":[],\"out1\":{\"on\":true}}",
		"{\"out1\":{}} garbage",
		"{\"out1\":{}}[]",
	};
	hq_integration_status_t status;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_state(NULL));

	for (size_t attempt = 0;
	     attempt < sizeof(rejected) / sizeof(rejected[0]); attempt++) {
		TEST_ASSERT_EQUAL_INT_MESSAGE(
			HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			hq_integration_publish_state(rejected[attempt]),
			rejected[attempt]);
	}

	/* Nothing reached the state topic and no publication was counted. */
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(0, status.published_states);
}

static void test_publish_state_rejects_a_document_that_does_not_fit(void)
{
	static char document[HQ_INTEGRATION_STATE_MAX_BYTES + 512u];
	const size_t text_length = HQ_INTEGRATION_STATE_MAX_BYTES + 128u;
	size_t written;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	written = (size_t)snprintf(document, sizeof(document),
				   "{\"out1\":{\"text\":\"");
	memset(document + written, 'x', text_length);
	written += text_length;
	(void)snprintf(document + written, sizeof(document) - written, "\"}}");

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_state(document));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(0, status_snapshot().published_states);
}

static void test_publish_state_respects_the_transport_message_bound(void)
{
	static char direct[MOCK_MAX_MSG_LEN + 1u];
	static char document[TEST_STATE_PAYLOAD_MAX_BYTES + 256u];
	const size_t text_length = TEST_STATE_PAYLOAD_MAX_BYTES;
	size_t written;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	/* The double enforces the same boundary as mqtt_app_publish(): a message
	 * whose length including the NUL reaches the bound is rejected, the
	 * longest message below it is accepted whole. */
	memset(direct, 'x', MOCK_MAX_MSG_LEN);
	direct[MOCK_MAX_MSG_LEN] = '\0';
	TEST_ASSERT_FALSE(
		mqtt_app_publish(NODERED_STATE_TOPIC, direct, 1, true));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	direct[MOCK_MAX_MSG_LEN - 1u] = '\0';
	TEST_ASSERT_TRUE(
		mqtt_app_publish(NODERED_STATE_TOPIC, direct, 1, true));
	TEST_ASSERT_EQUAL_INT(1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(direct, mock_publishes[0].message);
	mock_publish_count = 0;

	/* A document whose envelope cannot fit one transport message is rejected
	 * as an invalid argument, not cached as the last state and not sent. */
	written = (size_t)snprintf(document, sizeof(document),
				   "{\"out1\":{\"text\":\"");
	memset(document + written, 'x', text_length);
	written += text_length;
	(void)snprintf(document + written, sizeof(document) - written, "\"}}");

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_state(document));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(0, status_snapshot().published_states);
}

static void test_publish_state_requires_a_connection(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_CONNECTED,
		hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);

	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      status.last_error);
	TEST_ASSERT_EQUAL_INT(0, status.published_states);
}

/* ------------------------------------------------------------------------- */
/* reconnect                                                                 */
/* ------------------------------------------------------------------------- */

static void
test_reconnect_republishes_meta_availability_and_the_last_state(void)
{
	char last_state[MOCK_MAX_MSG_LEN];
	hq_integration_status_t status;
	int index;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	index = find_publish(NODERED_STATE_TOPIC, 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	(void)snprintf(last_state, sizeof(last_state), "%s",
		       mock_publishes[index].message);

	/* A broker restart without persistence loses the retained messages; the
	 * device rebuilds them on its next connect. */
	mock_publish_count = 0;
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();

	TEST_ASSERT_EQUAL_INT(3, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(NODERED_META_TOPIC, mock_publishes[0].topic);
	TEST_ASSERT_TRUE(mock_publishes[0].retain);
	TEST_ASSERT_EQUAL_STRING(NODERED_AVAILABILITY_TOPIC,
				 mock_publishes[1].topic);
	TEST_ASSERT_EQUAL_STRING("online", mock_publishes[1].message);
	TEST_ASSERT_EQUAL_STRING(NODERED_STATE_TOPIC, mock_publishes[2].topic);
	TEST_ASSERT_EQUAL_STRING(last_state, mock_publishes[2].message);
	TEST_ASSERT_TRUE(mock_publishes[2].retain);

	/* The republished document is the state of the device, not a new
	 * publication of the application. */
	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(1, status.published_states);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status.connection);
}

static void test_a_session_without_a_state_publishes_no_state_on_connect(void)
{
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();

	TEST_ASSERT_EQUAL_INT(2, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(NODERED_STATE_TOPIC));
}

/* ------------------------------------------------------------------------- */
/* deinit                                                                    */
/* ------------------------------------------------------------------------- */

static void test_deinit_publishes_offline_and_releases_the_transport(void)
{
	hq_integration_status_t status;
	int index;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	hq_integration_deinit();

	/* The DISCONNECT a clean shutdown sends suppresses the will, so deinit
	 * reports `offline` itself. */
	index = find_publish(NODERED_AVAILABILITY_TOPIC, 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_EQUAL_STRING("offline", mock_publishes[index].message);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[index].qos);
	TEST_ASSERT_TRUE(mock_publishes[index].retain);
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(NODERED_AVAILABILITY_TOPIC));

	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);
	/* The will is consumer-owned state that survives mqtt_app_deinit(): it is
	 * cleared so a later session cannot inherit this availability topic. */
	TEST_ASSERT_EQUAL_INT(1, mock_will_clear_count);
	TEST_ASSERT_FALSE(mock_will.active);

	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_OFFLINE,
			      status.connection);
	TEST_ASSERT_FALSE(status.initialized);
}

static void test_deinit_is_idempotent(void)
{
	TEST_ASSERT_TRUE(init_integration());

	hq_integration_deinit();
	mock_publish_count = 0;
	hq_integration_deinit();

	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);
	/* The will was registered once, by init(). */
	TEST_ASSERT_EQUAL_INT(1, mock_will_set_count);
	TEST_ASSERT_EQUAL_INT(1, mock_will_clear_count);
}

static void test_reinit_after_deinit_starts_a_new_session(void)
{
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	hq_integration_deinit();

	mock_publish_count = 0;
	TEST_ASSERT_TRUE(init_integration());

	/* A new session starts from an empty state: the document of the previous
	 * one is not the state of this device any more. */
	TEST_ASSERT_EQUAL_INT(2, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(NODERED_META_TOPIC, mock_publishes[0].topic);
	TEST_ASSERT_EQUAL_STRING(NODERED_AVAILABILITY_TOPIC,
				 mock_publishes[1].topic);
	TEST_ASSERT_EQUAL_INT(0, status_snapshot().published_states);
	TEST_ASSERT_EQUAL_STRING(NODERED_AVAILABILITY_TOPIC, mock_will.topic);
	TEST_ASSERT_TRUE(mock_will.active);
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
	unsigned calls;
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1u];
	char payload[256];
	hq_integration_command_result_t result;
	const char *response;
	void *defer_token;
} command_recorder_t;

static command_recorder_t s_command;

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
	recorder->defer_token = command->defer_token;

	if (recorder->result != HQ_INTEGRATION_COMMAND_UNHANDLED &&
	    recorder->response != NULL) {
		(void)snprintf(response_json, response_size, "%s",
			       recorder->response);
	}

	return recorder->result;
}

/** Build a command_payload envelope for @p params. */
static const char *command_envelope(const char *command_id, const char *corr_id,
				    const char *params)
{
	static char buffer[CONFIG_MQTT_APP_MESSAGE_MAX_LEN + 256];

	(void)snprintf(buffer, sizeof(buffer),
		       "{\"v\":1,\"ts\":123,\"command_id\":\"%s\","
		       "\"corr_id\":\"%s\",\"expires_at\":9999999999,"
		       "\"params\":%s}",
		       command_id, corr_id,
		       params != NULL ? params : "{}");
	return buffer;
}

static void deliver_command(const char *name, const char *payload)
{
	char topic[160];

	(void)snprintf(topic, sizeof(topic),
		       "hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID
		       "/cmd/%s",
		       name);
	mqtt_app_mock_deliver_message(topic, payload, strlen(payload));
}

static void assert_command_result(const mock_publish_record_t *record,
				  const char *corr_id, bool ok,
				  const char *code)
{
	cJSON *document;
	const cJSON *member;

	TEST_ASSERT_EQUAL_STRING(NODERED_COMMAND_RESULT_TOPIC("out1.set"),
				 record->topic);
	TEST_ASSERT_EQUAL_INT(1, record->qos);
	TEST_ASSERT_FALSE(record->retain);

	document = cJSON_Parse(record->message);
	TEST_ASSERT_NOT_NULL_MESSAGE(document, record->message);
	TEST_ASSERT_EQUAL_INT(
		1, cJSON_GetObjectItemCaseSensitive(document, "v")->valueint);
	TEST_ASSERT_TRUE(cJSON_IsNumber(
		cJSON_GetObjectItemCaseSensitive(document, "ts")));
	member = cJSON_GetObjectItemCaseSensitive(document, "corr_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING(corr_id, member->valuestring);
	member = cJSON_GetObjectItemCaseSensitive(document, "ok");
	TEST_ASSERT_TRUE(cJSON_IsBool(member));
	TEST_ASSERT_EQUAL(ok, cJSON_IsTrue(member));
	member = cJSON_GetObjectItemCaseSensitive(document, "code");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING(code, member->valuestring);
	for (member = document->child; member != NULL; member = member->next) {
		const bool known =
			strcmp(member->string, "v") == 0 ||
			strcmp(member->string, "ts") == 0 ||
			strcmp(member->string, "corr_id") == 0 ||
			strcmp(member->string, "ok") == 0 ||
			strcmp(member->string, "code") == 0 ||
			strcmp(member->string, "error") == 0 ||
			strcmp(member->string, "response") == 0;

		TEST_ASSERT_TRUE_MESSAGE(known, member->string);
	}
	cJSON_Delete(document);
}

static void test_on_command_requires_initialization(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_on_command(record_command,
							&s_command));
}

static void test_on_command_subscribes_persistently_to_the_command_filter(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_FALSE(status_snapshot().command_handler_set);
	TEST_ASSERT_EQUAL_INT(0, mock_subscribe_count);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	TEST_ASSERT_EQUAL_INT(1, mock_subscribe_count);
	TEST_ASSERT_EQUAL_STRING(NODERED_COMMAND_FILTER,
				 mock_subscribes[0].topic);
	TEST_ASSERT_EQUAL_INT(1, mock_subscribes[0].qos);

	status = status_snapshot();
	TEST_ASSERT_TRUE(status.command_handler_set);

	/* Unregistering drops the handler and its subscription. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(NULL, NULL));
	TEST_ASSERT_FALSE(status_snapshot().command_handler_set);
	deliver_command("out1.set", command_envelope("c1", "r1", "{}"));
	TEST_ASSERT_EQUAL_INT(0, s_command.calls);
}

static void test_command_is_delivered_and_answered(void)
{
	cJSON *document;
	cJSON *member;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = "{\"on\":true,\"brightness\":42}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-1", "corr-1",
					 "{\"on\":true,\"level\":0}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_STRING("out1.set", s_command.name);
	TEST_ASSERT_EQUAL_STRING("{\"on\":true,\"level\":0}",
				 s_command.payload);

	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-1", true, "ok");

	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "on"));
	member = cJSON_GetObjectItemCaseSensitive(document, "response");
	TEST_ASSERT_TRUE(cJSON_IsObject(member));
	TEST_ASSERT_TRUE(cJSON_IsTrue(
		cJSON_GetObjectItemCaseSensitive(member, "on")));
	TEST_ASSERT_EQUAL_INT(
		42,
		cJSON_GetObjectItemCaseSensitive(member, "brightness")->valueint);
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(1, status_snapshot().received_commands);
}

static void test_deferred_command_result_preserves_correlation_and_idempotency(void)
{
	void *token;
	int base;
	cJSON *document;
	cJSON *response;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_DEFERRED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command, &s_command));
	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-deferred", "corr-deferred", "{}"));
	TEST_ASSERT_EQUAL_UINT(1u, s_command.calls);
	TEST_ASSERT_NOT_NULL(s_command.defer_token);
	TEST_ASSERT_EQUAL_INT(base, mock_publish_count);
	token = s_command.defer_token;

	/* A QoS redelivery cannot execute the command a second time while its
	 * first delivery is still pending. */
	deliver_command("out1.set",
			command_envelope("cmd-deferred", "corr-pending-duplicate", "{}"));
	TEST_ASSERT_EQUAL_UINT(1u, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base, mock_publish_count);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_deferred_result(
			token, HQ_INTEGRATION_COMMAND_ACCEPTED,
			"{\"code\":\"ok\",\"value\":42}"));
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-deferred", true, "ok");
	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	response = cJSON_GetObjectItemCaseSensitive(document, "response");
	TEST_ASSERT_TRUE(cJSON_IsObject(response));
	TEST_ASSERT_EQUAL_INT(
		42, cJSON_GetObjectItemCaseSensitive(response, "value")->valueint);
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_deferred_result(
			token, HQ_INTEGRATION_COMMAND_ACCEPTED, "{}"));
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);

	/* Once complete, the normal idempotency window answers a redelivery with
	 * the stored response and the new delivery's correlation id. */
	deliver_command("out1.set",
			command_envelope("cmd-deferred", "corr-complete-duplicate", "{}"));
	TEST_ASSERT_EQUAL_UINT(1u, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	assert_command_result(&mock_publishes[base + 1], "corr-complete-duplicate",
			      true, "ok");
}

static void test_command_without_params_delivers_an_empty_object(void)
{
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			"{\"v\":1,\"ts\":1,\"command_id\":\"c1\","
			"\"corr_id\":\"r1\",\"expires_at\":2}");

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_STRING("{}", s_command.payload);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "r1", true, "ok");
}

static void test_rejected_command_carries_the_reason_and_response(void)
{
	cJSON *document;
	cJSON *member;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_REJECTED;
	s_command.response =
		"{\"error\":\"out of range\",\"min\":0,\"max\":100}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set", command_envelope("cmd-2", "corr-2",
						     "{\"level\":101}"));

	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-2", false,
			      "rejected");

	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	member = cJSON_GetObjectItemCaseSensitive(document, "error");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("out of range", member->valuestring);
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "min"));
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "max"));
	member = cJSON_GetObjectItemCaseSensitive(document, "response");
	TEST_ASSERT_TRUE(cJSON_IsObject(member));
	TEST_ASSERT_TRUE(cJSON_IsString(
		cJSON_GetObjectItemCaseSensitive(member, "error")));
	TEST_ASSERT_EQUAL_INT(
		0, cJSON_GetObjectItemCaseSensitive(member, "min")->valueint);
	TEST_ASSERT_EQUAL_INT(
		100,
		cJSON_GetObjectItemCaseSensitive(member, "max")->valueint);
	cJSON_Delete(document);
}

static void test_unhandled_command_is_answered_unknown_command(void)
{
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_UNHANDLED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set", command_envelope("cmd-3", "corr-3", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-3", false,
			      "unknown_command");
}

static void test_a_command_name_over_the_bound_is_answered_unknown_command(void)
{
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 2u];
	int base;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	memset(name, 'a', sizeof(name) - 1u);
	name[sizeof(name) - 1u] = '\0';

	base = mock_publish_count;
	deliver_command(name, command_envelope("cmd-4", "corr-4", "{}"));

	TEST_ASSERT_EQUAL_UINT(0u, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	TEST_ASSERT_NOT_NULL(strstr(mock_publishes[base].message,
				    "\"code\":\"unknown_command\""));
}

static void test_malformed_command_envelopes_are_rejected(void)
{
	static const struct {
		const char *payload;
		const char *corr_id;
	} cases[] = {
		{ "not json", "" },
		{ "[]", "" },
		{ "{\"v\":2,\"ts\":1,\"command_id\":\"c1\","
		  "\"corr_id\":\"r1\",\"expires_at\":2}",
		  "r1" },
		{ "{\"v\":1,\"ts\":1,\"corr_id\":\"r2\","
		  "\"expires_at\":2}",
		  "r2" },
		{ "{\"v\":1,\"ts\":1,\"command_id\":\"c3\","
		  "\"expires_at\":2}",
		  "" },
		{ "{\"v\":1,\"ts\":1,\"command_id\":\"c4\","
		  "\"corr_id\":\"r4\",\"expires_at\":2,\"params\":[]}",
		  "r4" },
		{ "{\"v\":1,\"ts\":1,\"command_id\":\"c5\","
		  "\"corr_id\":\"r5\",\"expires_at\":2,\"extra\":true}",
		  "r5" },
		{ "{\"v\":1,\"command_id\":\"c6\",\"corr_id\":\"r6\","
		  "\"expires_at\":2}",
		  "r6" },
		{ "{\"v\":1,\"ts\":1,\"command_id\":\"c7\","
		  "\"corr_id\":\"r7\"}",
		  "r7" },
		{ "{\"v\":1.5,\"ts\":1,\"command_id\":\"c8\","
		  "\"corr_id\":\"r8\",\"expires_at\":2}",
		  "r8" },
		{ "{\"v\":1,\"ts\":1.5,\"command_id\":\"c9\","
		  "\"corr_id\":\"r9\",\"expires_at\":2}",
		  "r9" },
		{ "{\"v\":1,\"ts\":1,\"command_id\":\"c10\","
		  "\"corr_id\":\"r10\",\"expires_at\":2.5}",
		  "r10" },
	};
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]);
	     index++) {
		base = mock_publish_count;
		deliver_command("out1.set", cases[index].payload);

		TEST_ASSERT_EQUAL_INT_MESSAGE(0, s_command.calls,
					      cases[index].payload);
		TEST_ASSERT_EQUAL_INT_MESSAGE(base + 1, mock_publish_count,
					      cases[index].payload);
		assert_command_result(&mock_publishes[base],
				      cases[index].corr_id, false, "malformed");
	}

	TEST_ASSERT_EQUAL_INT(0, status_snapshot().received_commands);
}

/* The envelope is only valid on its full, explicit length: a command followed
 * by an embedded NUL and arbitrary bytes is rejected, not executed. */
static void test_command_with_an_embedded_nul_is_rejected(void)
{
	static const char k_binary_payload[] =
		"{\"v\":1,\"ts\":123,\"command_id\":\"c-nul\","
		"\"corr_id\":\"r-nul\",\"expires_at\":9999999999,"
		"\"params\":{}}\0 trailing";
	char topic[160];
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	(void)snprintf(topic, sizeof(topic),
		       "hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_DEVICE_ID
		       "/cmd/out1.set");
	base = mock_publish_count;
	mqtt_app_mock_deliver_message(topic, k_binary_payload,
				      sizeof(k_binary_payload) - 1u);

	TEST_ASSERT_EQUAL_INT(0, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "", false, "malformed");
}

static void test_command_echoes_a_long_corr_id_completely(void)
{
	char corr_id[401];
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	memset(corr_id, 'x', sizeof(corr_id) - 1u);
	corr_id[sizeof(corr_id) - 1u] = '\0';

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-long", corr_id, "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], corr_id, true, "ok");
}

/* A command that is larger than the historical 512-byte reception limit but
 * still one message of the transport is a valid command: the complete corr_id
 * is preserved and echoed. */
static void test_a_command_larger_than_512_bytes_is_accepted(void)
{
	char corr_id[600];
	const char *envelope;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = "{\"on\":true}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	memset(corr_id, 'r', sizeof(corr_id) - 1u);
	corr_id[sizeof(corr_id) - 1u] = '\0';

	envelope = command_envelope("cmd-big", corr_id, "{}");
	TEST_ASSERT_GREATER_THAN(512, (int)strlen(envelope));
	TEST_ASSERT_LESS_THAN((int)CONFIG_MQTT_APP_MESSAGE_MAX_LEN,
			      (int)strlen(envelope));

	base = mock_publish_count;
	deliver_command("out1.set", envelope);

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], corr_id, true, "ok");
}

/* No local limit below the transport bound rejects a command: a corr_id
 * longer than half of one message  is still a valid
 * identity when the complete envelope fits one message. The handler runs and
 * the complete identifier is echoed. */
static void test_command_corr_id_longer_than_half_a_message_is_accepted(void)
{
	/* Longer than half of one message, short enough that the envelope
	 * (about 110 bytes of framing) still fits one message. */
	char corr_id[CONFIG_MQTT_APP_MESSAGE_MAX_LEN / 2u + 64u];
	const char *envelope;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	memset(corr_id, 'c', sizeof(corr_id) - 1u);
	corr_id[sizeof(corr_id) - 1u] = '\0';
	TEST_ASSERT_GREATER_THAN((int)(CONFIG_MQTT_APP_MESSAGE_MAX_LEN / 2u),
				 (int)strlen(corr_id));

	envelope = command_envelope("cmd-half", corr_id, "{}");
	TEST_ASSERT_LESS_THAN((int)CONFIG_MQTT_APP_MESSAGE_MAX_LEN,
			      (int)strlen(envelope));

	base = mock_publish_count;
	deliver_command("out1.set", envelope);

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], corr_id, true, "ok");
}

/* The nested `response` member preserves the handler's answer whatever JSON
 * value it is, not only an object. */
static void test_command_result_preserves_every_json_response_value(void)
{
	static const char *const responses[] = {
		"[\"done\",\"ok\"]",
		"\"done\"",
		"42",
		"true",
		"null",
	};

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	for (size_t index = 0;
	     index < sizeof(responses) / sizeof(responses[0]); index++) {
		cJSON *expected;
		cJSON *document;
		cJSON *member;
		int base = mock_publish_count;
		char command_id[32];

		/* A distinct id per answer: the idempotency window answers a
		 * duplicate from the first result and never calls the handler
		 * again. */
		(void)snprintf(command_id, sizeof(command_id), "cmd-any-%u",
			       (unsigned)index);

		s_command.calls = 0;
		s_command.response = responses[index];
		deliver_command("out1.set",
				command_envelope(command_id, "r-any", "{}"));

		TEST_ASSERT_EQUAL_INT(1, s_command.calls);
		TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
		assert_command_result(&mock_publishes[base], "r-any", true,
				      "ok");

		document = cJSON_Parse(mock_publishes[base].message);
		TEST_ASSERT_NOT_NULL(document);
		member = cJSON_GetObjectItemCaseSensitive(document, "response");
		expected = cJSON_Parse(responses[index]);
		TEST_ASSERT_NOT_NULL(expected);
		TEST_ASSERT_TRUE(cJSON_Compare(member, expected, true));
		cJSON_Delete(expected);
		cJSON_Delete(document);
	}
}

/* A handler answer that is not JSON never becomes a silent success without the
 * response: it is answered with a negative result. */
static void test_a_handler_response_that_is_not_json_reports_an_error(void)
{
	cJSON *document;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = "{\"broken";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-bad", "corr-bad", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-bad", false,
			      "error");

	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_string_member(document, "error", "invalid handler response");
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "response"));
	cJSON_Delete(document);

	/* A rejected command with a broken response is reported the same way. */
	s_command.result = HQ_INTEGRATION_COMMAND_REJECTED;
	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-bad2", "corr-bad2", "{}"));

	TEST_ASSERT_EQUAL_INT(2, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-bad2", false,
			      "error");

	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_string_member(document, "error", "invalid handler response");
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "response"));
	cJSON_Delete(document);
}

static void test_maximum_length_ids_and_command_name_get_a_result(void)
{
	char site_id[HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	char device_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1u];
	char topic[256];
	char result_topic[256];
	hq_integration_config_t config = k_config;
	cJSON *document;
	const cJSON *member;
	int base;

	memset(site_id, 's', sizeof(site_id) - 1u);
	site_id[sizeof(site_id) - 1u] = '\0';
	memset(device_id, 'd', sizeof(device_id) - 1u);
	device_id[sizeof(device_id) - 1u] = '\0';
	memset(name, 'c', sizeof(name) - 1u);
	name[sizeof(name) - 1u] = '\0';

	config.site_id = site_id;
	config.integration_id = device_id;
	config.device_name = device_id;

	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	(void)snprintf(topic, sizeof(topic), "hq/v1/%s/%s/cmd/%s",
		       site_id, device_id, name);
	(void)snprintf(result_topic, sizeof(result_topic),
		       "hq/v1/%s/%s/cmd/%s/res", site_id, device_id, name);

	base = mock_publish_count;
	{
		const char *payload =
			command_envelope("cmd-max", "corr-max", "{}");

		mqtt_app_mock_deliver_message(topic, payload,
					      strlen(payload));
	}

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_STRING(name, s_command.name);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(result_topic, mock_publishes[base].topic);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[base].qos);
	TEST_ASSERT_FALSE(mock_publishes[base].retain);

	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	member = cJSON_GetObjectItemCaseSensitive(document, "corr_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("corr-max", member->valuestring);
	member = cJSON_GetObjectItemCaseSensitive(document, "ok");
	TEST_ASSERT_TRUE(cJSON_IsTrue(member));
	cJSON_Delete(document);
}

/* ------------------------------------------------------------------------- */
/* Idempotency window and expiry                                             */
/* ------------------------------------------------------------------------- */

/* Size of the window the profile configures. The test declares it the same
 * way the component does, so a profile that lowers
 * HQ_NODERED_COMMAND_WINDOW still exercises the same window. */
#ifndef CONFIG_HQ_NODERED_COMMAND_WINDOW
#define CONFIG_HQ_NODERED_COMMAND_WINDOW 16
#endif
#define TEST_COMMAND_WINDOW ((unsigned)CONFIG_HQ_NODERED_COMMAND_WINDOW)

/* Test injection of the two inputs the wall clock is built from: the
 * monotonic clock (uptime) and the `ts` of the controller heartbeat. The
 * component exports no header of its own, so the declarations live here. */
void nodered_integration_set_uptime_source(uint32_t (*source)(void));
void nodered_integration_note_controller_heartbeat(uint64_t ts_ms);

/* The same holds for the health document and for the free heap it reports:
 * the host build has no heap statistic, and a test must not wait
 * CONFIG_HQ_NODERED_HEALTH_PERIOD_S seconds for one publication. */
hq_integration_result_t nodered_integration_publish_health(void);
void nodered_integration_set_free_heap_source(bool (*source)(uint32_t *bytes));
void nodered_integration_set_health_period_s(uint32_t period_s);
void nodered_integration_set_health_timer_start_source(
	osal_status_t (*source)(osal_timer_id_t, uint32_t));
void nodered_integration_set_health_timer_delete_source(
	osal_status_t (*source)(osal_timer_id_t, uint32_t));

/* Period of the health document the configuration asks for: 30 s unless the
 * profile that builds the suite configured another one. */
#ifndef CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS
#define CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS 10000
#endif
#ifndef CONFIG_HQ_NODERED_HEALTH_PERIOD_S
#define CONFIG_HQ_NODERED_HEALTH_PERIOD_S 30
#endif

/* The event sequence number is only exhausted after four billion events, so
 * the tests set it through this test-only hook. */
void nodered_integration_set_event_seq(uint32_t seq);

/* The boot id is drawn from an injected random source. */
void nodered_integration_set_random_source(uint32_t (*source)(void));

#define TEST_BOOT_ID 0xb007c0deu

static uint32_t fixed_random(void)
{
	return TEST_BOOT_ID;
}

static uint32_t s_uptime_ms;

static uint32_t fake_uptime_ms(void)
{
	return s_uptime_ms;
}

/** Feed the component uptime @p uptime_ms from now on. */
static void use_uptime(uint32_t uptime_ms)
{
	s_uptime_ms = uptime_ms;
	nodered_integration_set_uptime_source(fake_uptime_ms);
}

/** A command_payload envelope whose `expires_at` is @p expires_at. */
static const char *command_envelope_expiring(const char *command_id,
					     const char *corr_id,
					     uint64_t expires_at)
{
	static char buffer[512];

	(void)snprintf(buffer, sizeof(buffer),
		       "{\"v\":1,\"ts\":123,\"command_id\":\"%s\","
		       "\"corr_id\":\"%s\",\"expires_at\":%llu,"
		       "\"params\":{}}",
		       command_id, corr_id, (unsigned long long)expires_at);
	return buffer;
}

static void test_duplicate_command_is_answered_from_the_window(void)
{
	cJSON *document;
	cJSON *response;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = "{\"on\":true}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-dup", "corr-1", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);

	/* QoS 1 delivers the command twice: the handler must not see it again
	 * and the window answers with the result of the first delivery. */
	s_command.response = "{\"on\":false}";
	deliver_command("out1.set",
			command_envelope("cmd-dup", "corr-2", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(1, status_snapshot().received_commands);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	/* The result answers the corr_id of the delivery it answers. */
	assert_command_result(&mock_publishes[base + 1], "corr-2", true, "ok");

	document = cJSON_Parse(mock_publishes[base + 1].message);
	TEST_ASSERT_NOT_NULL(document);
	response = cJSON_GetObjectItemCaseSensitive(document, "response");
	TEST_ASSERT_TRUE(cJSON_IsObject(response));
	TEST_ASSERT_TRUE(cJSON_IsTrue(
		cJSON_GetObjectItemCaseSensitive(response, "on")));
	cJSON_Delete(document);
}

static void test_duplicate_of_a_rejected_command_repeats_the_rejection(void)
{
	cJSON *document;
	const cJSON *member;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_REJECTED;
	s_command.response = "{\"error\":\"busy\",\"retry_ms\":500}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-busy", "corr-busy", "{}"));
	deliver_command("out1.set",
			command_envelope("cmd-busy", "corr-busy", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	for (int delivery = 0; delivery < 2; delivery++) {
		assert_command_result(&mock_publishes[base + delivery],
				      "corr-busy", false, "rejected");

		document = cJSON_Parse(mock_publishes[base + delivery].message);
		TEST_ASSERT_NOT_NULL(document);
		member = cJSON_GetObjectItemCaseSensitive(document, "error");
		TEST_ASSERT_TRUE(cJSON_IsString(member));
		TEST_ASSERT_EQUAL_STRING("busy", member->valuestring);
		member = cJSON_GetObjectItemCaseSensitive(document, "response");
		TEST_ASSERT_TRUE(cJSON_IsObject(member));
		TEST_ASSERT_EQUAL_INT(
			500, cJSON_GetObjectItemCaseSensitive(member,
							      "retry_ms")
				     ->valueint);
		cJSON_Delete(document);
	}
}

/* An answer the handler gave is not JSON, so the result is an error: a
 * duplicate repeats that error and never runs the handler again. */
static void test_duplicate_of_an_invalid_response_repeats_the_error(void)
{
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = "{\"broken";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-broken", "corr-broken", "{}"));
	deliver_command("out1.set",
			command_envelope("cmd-broken", "corr-broken", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	assert_command_result(&mock_publishes[base + 1], "corr-broken", false,
			      "error");
}

/* The duplicate of a command the handler does not handle repeats the answer
 * and is not delivered to the handler again. */
static void test_duplicate_of_an_unhandled_command_is_not_delivered(void)
{
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_UNHANDLED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope("cmd-unhandled", "corr-u", "{}"));
	deliver_command("out1.set",
			command_envelope("cmd-unhandled", "corr-u", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	assert_command_result(&mock_publishes[base + 1], "corr-u", false,
			      "unknown_command");
}

static void test_command_window_keeps_only_the_last_commands(void)
{
	char command_id[32];
	unsigned window = TEST_COMMAND_WINDOW;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	/* One command more than the window holds: the oldest leaves it. */
	for (unsigned index = 0; index <= window; index++) {
		(void)snprintf(command_id, sizeof(command_id), "cmd-%u",
			       index);
		s_command.calls = 0;
		deliver_command("out1.set",
				command_envelope(command_id, "corr-w", "{}"));
		TEST_ASSERT_EQUAL_INT_MESSAGE(1, s_command.calls,
					      command_id);
	}
	TEST_ASSERT_EQUAL_INT((int)(window + 1u),
			      status_snapshot().received_commands);

	/* The newest command is still answered from the window ... */
	s_command.calls = 0;
	(void)snprintf(command_id, sizeof(command_id), "cmd-%u", window);
	deliver_command("out1.set", command_envelope(command_id, "corr-w", "{}"));
	TEST_ASSERT_EQUAL_INT(0, s_command.calls);

	/* ... and so is the second oldest, which the window still holds. */
	deliver_command("out1.set", command_envelope("cmd-1", "corr-w", "{}"));
	TEST_ASSERT_EQUAL_INT(0, s_command.calls);

	/* The oldest one left the window: a redelivery reaches the handler. */
	deliver_command("out1.set", command_envelope("cmd-0", "corr-w", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
}

/* The envelope bounds a command_id only by the size of the message it arrives
 * in, so an id longer than the inline field of a window record is a duplicate
 * like any other. */
static void
test_duplicate_of_a_long_command_id_is_answered_from_the_window(void)
{
	char command_id[200];
	char other_id[200];
	int base;

	memset(command_id, 'i', sizeof(command_id) - 1u);
	command_id[sizeof(command_id) - 1u] = '\0';
	memcpy(other_id, command_id, sizeof(other_id));
	/* Same first 64 characters, different id: a window that compared a
	 * prefix would answer this command with the result of the other one. */
	other_id[sizeof(other_id) - 2u] = 'j';

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = "{\"on\":true}";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope(command_id, "corr-l1", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);

	s_command.response = "{\"on\":false}";
	deliver_command("out1.set",
			command_envelope(command_id, "corr-l2", "{}"));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(1, status_snapshot().received_commands);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	assert_command_result(&mock_publishes[base + 1], "corr-l2", true, "ok");

	/* The window compares the whole id: a different long id is a command
	 * of its own and reaches the handler. */
	deliver_command("out1.set",
			command_envelope(other_id, "corr-l3", "{}"));
	TEST_ASSERT_EQUAL_INT(2, s_command.calls);

	/* A new session clears the window, including the id it held on the
	 * heap: the command is delivered again instead of being answered from
	 * a result of the previous session. */
	hq_integration_deinit();
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	s_command.calls = 0;
	deliver_command("out1.set",
			command_envelope(command_id, "corr-l4", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
}

/* The window belongs to the session: a new session must not answer a
 * command of the previous one from a result that is gone. */
static void test_a_new_session_starts_with_an_empty_window(void)
{
	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	deliver_command("out1.set",
			command_envelope("cmd-1", "corr-1", "{}"));
	deliver_command("out1.set",
			command_envelope("cmd-1", "corr-1", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);

	hq_integration_deinit();
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	s_command.calls = 0;
	deliver_command("out1.set",
			command_envelope("cmd-1", "corr-1", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
}

static void test_command_after_its_expiry_is_rejected(void)
{
	cJSON *document;
	const cJSON *member;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));

	/* The heartbeat said 1766000000000 at uptime 1000, so at uptime 1500
	 * the wall clock of the device is 1766000000500: the heartbeat plus
	 * the uptime elapsed since it arrived. */
	use_uptime(1000u);
	nodered_integration_note_controller_heartbeat(1766000000000ull);
	use_uptime(1500u);

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope_expiring("cmd-late", "corr-late",
						  1766000000499ull));

	TEST_ASSERT_EQUAL_INT(0, s_command.calls);
	TEST_ASSERT_EQUAL_INT(0, status_snapshot().received_commands);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-late", false,
			      "expired");

	/* The result is stamped with the wall clock, not with the uptime. */
	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(1766000000500LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);

	/* A command that expires now is not in the past. */
	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope_expiring("cmd-in-time",
						  "corr-in-time",
						  1766000000500ull));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-in-time", true,
			      "ok");
}

/* A redelivery of an expired command is answered with the stored expiry
 * instead of being judged against the clock it has moved past. */
static void test_duplicate_of_an_expired_command_is_answered_from_the_window(
	void)
{
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	use_uptime(1000u);
	nodered_integration_note_controller_heartbeat(1766000000000ull);

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope_expiring("cmd-late", "corr-1",
						  1765999999000ull));
	deliver_command("out1.set",
			command_envelope_expiring("cmd-late", "corr-2",
						  1765999999000ull));

	TEST_ASSERT_EQUAL_INT(0, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 2, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-1", false,
			      "expired");
	assert_command_result(&mock_publishes[base + 1], "corr-2", false,
			      "expired");
}

/* Before the first controller heartbeat the device has no wall clock: an
 * `expires_at` in the past cannot be judged and is not checked. */
static void test_expiry_is_not_checked_before_the_first_heartbeat(void)
{
	int base;

	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_command.response = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	use_uptime(5000u);

	base = mock_publish_count;
	deliver_command("out1.set",
			command_envelope_expiring("cmd-ancient", "corr-ancient",
						  1ull));

	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-ancient", true,
			      "ok");
}

/* Without a heartbeat the documents carry the uptime of the device; the wall
 * clock starts with the first heartbeat and not before it. */
static void test_documents_carry_the_uptime_until_a_heartbeat_arrives(void)
{
	cJSON *document;
	const cJSON *member;

	TEST_ASSERT_TRUE(init_integration());
	use_uptime(4242u);
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));

	document = published_document(NODERED_STATE_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(4242LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);

	/* From the first heartbeat on, the same document carries the wall
	 * clock: the heartbeat `ts` plus the uptime elapsed since. */
	nodered_integration_note_controller_heartbeat(1766000000000ull);
	use_uptime(4442u);
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));

	document = published_document(NODERED_STATE_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(1766000000200LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);
}

/* Rendezvous of the interleaving test below: the heartbeat writer parks inside
 * its uptime sample - the one it takes before it commits the heartbeat under
 * the state lock - so a snapshot taken beside it sees the write that sampled
 * but did not commit yet as entirely absent, and the next one as entirely
 * there. */
static volatile bool s_heartbeat_park_armed;
static volatile bool s_heartbeat_parked;
static volatile bool s_heartbeat_release;
static volatile bool s_heartbeat_finished;

static uint32_t parking_uptime_ms(void)
{
	if (s_heartbeat_park_armed && !s_heartbeat_parked) {
		s_heartbeat_parked = true;
		while (!s_heartbeat_release) {
			(void)osal_task_delay_ms(5u);
		}
	}
	return s_uptime_ms;
}

static void write_controller_heartbeat_task(void *arg)
{
	(void)arg;
	nodered_integration_note_controller_heartbeat(1766000100000ull);
	s_heartbeat_finished = true;
}

/* A snapshot taken beside a heartbeat in flight describes one point in time:
 * it pairs its own uptime with the heartbeat state committed up to that
 * moment, never an older uptime with a newer heartbeat (their difference - the
 * uptime elapsed since the heartbeat - would wrap and invent nearly 2^32 ms of
 * wall clock). */
static void
test_a_snapshot_beside_a_heartbeat_in_flight_stays_one_point_in_time(void)
{
	osal_task_id_t writer;
	cJSON *document;
	const cJSON *member;
	uint32_t waited_ms;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	/* The first heartbeat is committed before the writer parks in the next
	 * one: the snapshots below are judged against it. */
	nodered_integration_note_controller_heartbeat(1766000000000ull);
	use_uptime(2000u);

	s_heartbeat_park_armed = true;
	s_heartbeat_parked = false;
	s_heartbeat_release = false;
	s_heartbeat_finished = false;
	nodered_integration_set_uptime_source(parking_uptime_ms);
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&writer, "heartbeat_writer",
				 write_controller_heartbeat_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (waited_ms = 0; !s_heartbeat_parked && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_heartbeat_parked,
				 "the heartbeat writer never sampled");

	/* The writer has the uptime of its heartbeat but has not committed the
	 * heartbeat: a snapshot taken now carries the first heartbeat in full,
	 * with the uptime elapsed since it arrived. */
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(
				      NODERED_STATE_DOCUMENT));
	document = published_document(NODERED_STATE_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(1766000001000LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);

	/* The writer commits the heartbeat at the uptime it sampled. */
	s_heartbeat_release = true;
	for (waited_ms = 0; !s_heartbeat_finished && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_heartbeat_finished,
				 "the heartbeat writer never committed");

	/* The next snapshot carries the second heartbeat in full: its `ts` plus
	 * the uptime elapsed since it arrived. */
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(
				      NODERED_STATE_DOCUMENT));
	document = published_document(NODERED_STATE_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(1766000100000LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(writer));
	s_heartbeat_park_armed = false;
}

/* ------------------------------------------------------------------------- */
/* Controller heartbeat                                                      */
/* ------------------------------------------------------------------------- */

typedef struct heartbeat_observer {
	int calls;
	uint64_t ts_ms;
	uint32_t seq;
	void *user_data;
} heartbeat_observer_t;

static void observe_heartbeat(uint64_t ts_ms, uint32_t seq, void *user_data)
{
	heartbeat_observer_t *observer = user_data;

	observer->calls++;
	observer->ts_ms = ts_ms;
	observer->seq = seq;
	observer->user_data = user_data;
}

static void deliver_heartbeat(const char *payload)
{
	mqtt_app_mock_deliver_message(NODERED_HEARTBEAT_TOPIC, payload,
				      strlen(payload));
}

static void test_controller_heartbeat_is_subscribed_and_delivered(void)
{
	hq_integration_config_t config = k_config;
	heartbeat_observer_t observer = { 0 };

	config.room_id = NODERED_ROOM_ID;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(1, mock_subscribe_count);
	TEST_ASSERT_EQUAL_STRING(NODERED_HEARTBEAT_TOPIC,
				 mock_subscribes[0].topic);
	TEST_ASSERT_EQUAL_INT(0, mock_subscribes[0].qos);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_controller_heartbeat(observe_heartbeat,
							&observer));
	/* The subscription belongs to the room, not to the handler: registering
	 * it again does not duplicate the subscription. */
	TEST_ASSERT_EQUAL_INT(1, mock_subscribe_count);

	deliver_heartbeat("{\"v\":1,\"ts\":1766000000000,"
			  "\"seq\":42,\"gm_id\":\"gm-1\"}");
	TEST_ASSERT_EQUAL_INT(1, observer.calls);
	TEST_ASSERT_EQUAL_INT64(1766000000000LL,
				(int64_t)observer.ts_ms);
	TEST_ASSERT_EQUAL_UINT32(42u, observer.seq);
	TEST_ASSERT_EQUAL_PTR(&observer, observer.user_data);

	/* A removed handler receives no further heartbeats. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_controller_heartbeat(NULL, NULL));
	deliver_heartbeat("{\"v\":1,\"ts\":1766000001000,"
			  "\"seq\":43}");
	TEST_ASSERT_EQUAL_INT(1, observer.calls);
}

static void test_controller_heartbeat_listeners_are_independent(void)
{
	hq_integration_config_t config = k_config;
	heartbeat_observer_t first = { 0 };
	heartbeat_observer_t second = { 0 };

	config.room_id = NODERED_ROOM_ID;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_controller_heartbeat(observe_heartbeat,
								     &first));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_controller_heartbeat(observe_heartbeat,
								     &second));
	deliver_heartbeat("{\"v\":1,\"ts\":1766000000000,\"seq\":42}");
	TEST_ASSERT_EQUAL_INT(1, first.calls);
	TEST_ASSERT_EQUAL_INT(1, second.calls);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_off_controller_heartbeat(observe_heartbeat,
								      &first));
	deliver_heartbeat("{\"v\":1,\"ts\":1766000001000,\"seq\":43}");
	TEST_ASSERT_EQUAL_INT(1, first.calls);
	TEST_ASSERT_EQUAL_INT(2, second.calls);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK, hq_integration_on_controller_heartbeat(NULL, NULL));
	deliver_heartbeat("{\"v\":1,\"ts\":1766000002000,\"seq\":44}");
	TEST_ASSERT_EQUAL_INT(2, second.calls);
}

static void test_malformed_heartbeat_is_ignored(void)
{
	static const char *const k_bad_payloads[] = {
		"",
		"not json",
		"[]",
		"{\"v\":1,\"ts\":1}",
		"{\"v\":2,\"ts\":1,\"seq\":2}",
		"{\"v\":1,\"ts\":\"1\",\"seq\":2}",
		"{\"v\":1,\"ts\":1,\"seq\":1.5}",
		"{\"v\":1,\"ts\":-1,\"seq\":2}",
		"{\"v\":1,\"ts\":1,\"seq\":-1}",
		"{\"v\":1,\"ts\":1,\"seq\":4294967296}",
		"{\"v\":1,\"ts\":1,\"seq\":1,\"gm_id\":3}",
		"{\"v\":1,\"ts\":1,\"seq\":1,\"extra\":true}",
	};
	hq_integration_config_t config = k_config;
	heartbeat_observer_t observer = { 0 };
	cJSON *document;
	const cJSON *member;

	config.room_id = NODERED_ROOM_ID;
	use_uptime(1234u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_controller_heartbeat(observe_heartbeat,
							&observer));

	for (size_t index = 0;
	     index < sizeof(k_bad_payloads) / sizeof(k_bad_payloads[0]);
	     index++) {
		deliver_heartbeat(k_bad_payloads[index]);
	}
	TEST_ASSERT_EQUAL_INT(0, observer.calls);

	/* An ignored heartbeat never moves the wall clock: the document still
	 * carries the uptime of the device. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	document = published_document(NODERED_STATE_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(1234LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);
}

/* The MQTT payload carries an explicit length: a heartbeat followed by an
 * embedded NUL and arbitrary bytes is not a valid document, even though its
 * prefix parses. */
static void test_heartbeat_with_an_embedded_nul_is_ignored(void)
{
	static const char k_binary_payload[] =
		"{\"v\":1,\"ts\":1766000000000,\"seq\":7}\0"
		"{\"v\":1,\"ts\":1766000009000,\"seq\":8}";
	hq_integration_config_t config = k_config;
	heartbeat_observer_t observer = { 0 };
	cJSON *document;
	const cJSON *member;

	config.room_id = NODERED_ROOM_ID;
	use_uptime(1234u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_controller_heartbeat(observe_heartbeat,
							&observer));

	mqtt_app_mock_deliver_message(NODERED_HEARTBEAT_TOPIC,
				      k_binary_payload,
				      sizeof(k_binary_payload) - 1u);
	TEST_ASSERT_EQUAL_INT(0, observer.calls);

	/* The wall clock is untouched: the document still carries the uptime. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	document = published_document(NODERED_STATE_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "ts");
	TEST_ASSERT_TRUE(cJSON_IsNumber(member));
	TEST_ASSERT_EQUAL_INT64(1234LL, (int64_t)member->valuedouble);
	cJSON_Delete(document);
}

static void test_heartbeat_is_not_subscribed_without_a_room_id(void)
{
	heartbeat_observer_t observer = { 0 };

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(0, mock_subscribe_count);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_controller_heartbeat(observe_heartbeat,
							&observer));
	TEST_ASSERT_EQUAL_INT(0, mock_subscribe_count);
}

static void test_init_rejects_an_unusable_room_id(void)
{
	hq_integration_config_t config = k_config;

	config.room_id = "room/one";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.room_id = "room+";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	config = k_config;
	config.room_id = "";
	TEST_ASSERT_TRUE(hq_integration_init(&config) == HQ_INTEGRATION_OK);
	TEST_ASSERT_EQUAL_INT(0, mock_subscribe_count);
}

/* ------------------------------------------------------------------------- */
/* events: the event_payload of the contract                                 */
/* ------------------------------------------------------------------------- */

/* The members `event_payload` of contracts/mqtt.asyncapi.yaml declares. */
static const char *const k_event_payload_members[] = {
	"v", "ts", "seq", "event_id", "entity", "name", "data"
};

/* The members the schema requires: a document that lost one of them is a
 * document the contract refuses, whatever else it carries. */
static const char *const k_event_payload_required[] = {
	"v", "ts", "seq", "event_id", "entity", "name"
};

static void test_publish_event_builds_the_event_payload(void)
{
	cJSON *document;
	cJSON *data;

	/* The boot id comes from the random source, not from the uptime. */
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	use_uptime(1234u);
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("out1", "activated",
							   NULL));

	/* device_event is QoS 1 and never retained. */
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(NODERED_EVENT_TOPIC));
	TEST_ASSERT_EQUAL_STRING(NODERED_EVENT_TOPIC, mock_publishes[0].topic);
	TEST_ASSERT_EQUAL_INT(1, mock_publishes[0].qos);
	TEST_ASSERT_FALSE(mock_publishes[0].retain);

	document = published_document(NODERED_EVENT_TOPIC);
	assert_number_member(document, "v", 1);
	assert_number_member(document, "ts", 1234);
	assert_number_member(document, "seq", 1);
	/* `event_id` is `<boot id>-<seq>`, the boot id being TEST_BOOT_ID. */
	assert_string_member(document, "event_id", "b007c0de-1");
	assert_string_member(document, "entity", "out1");
	assert_string_member(document, "name", "activated");
	/* No `data` member when the event carries none. */
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "data"));
	assert_members_are_known(document, k_event_payload_members,
				 sizeof(k_event_payload_members) /
					 sizeof(k_event_payload_members[0]));
	cJSON_Delete(document);

	/* The second event advances `seq` and `event_id` together, and its data
	 * object is the `data` member of the schema. */
	use_uptime(1300u);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_event("reader", "tag_detected",
					     "{\"uid\":\"04a1b2c3\"}"));
	TEST_ASSERT_EQUAL_INT(2, mock_publish_count);

	document = cJSON_Parse(mock_publishes[1].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "ts", 1300);
	assert_number_member(document, "seq", 2);
	assert_string_member(document, "event_id", "b007c0de-2");
	assert_string_member(document, "entity", "reader");
	assert_string_member(document, "name", "tag_detected");
	data = cJSON_GetObjectItemCaseSensitive(document, "data");
	TEST_ASSERT_TRUE(cJSON_IsObject(data));
	assert_string_member(data, "uid", "04a1b2c3");
	assert_members_are_known(document, k_event_payload_members,
				 sizeof(k_event_payload_members) /
					 sizeof(k_event_payload_members[0]));
	cJSON_Delete(document);

	/* An event without data carries no `data` member at all. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("reader",
							   "tag_removed", ""));
	document = cJSON_Parse(mock_publishes[2].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "seq", 3);
	assert_string_member(document, "event_id", "b007c0de-3");
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document, "data"));
	assert_members_are_known(document, k_event_payload_members,
				 sizeof(k_event_payload_members) /
					 sizeof(k_event_payload_members[0]));
	cJSON_Delete(document);
}

static void test_publish_event_requires_a_valid_argument(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_publish_event("out1", "activated",
							   NULL));

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	/* An entity id and an event name are identifiers of the contract
	 * alphabet: an empty one, a space or a slash names nothing. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event(NULL, "activated",
							   NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("", "activated",
							   NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out1", NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out1", "", NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out 1", "activated",
							   NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out1", "act/ivated",
							   NULL));

	/* `data` is a JSON object of the schema. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out1", "activated",
							   "not json"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out1", "activated",
							   "[1,2]"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_publish_event("out1", "activated",
							   "{} trailing"));

	/* A refused event never consumes a sequence number. */
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	TEST_ASSERT_EQUAL_INT(1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(
		"{\"v\":1,\"ts\":1000,\"seq\":1,\"event_id\":\"b007c0de-1\","
		"\"entity\":\"out1\",\"name\":\"activated\"}",
		mock_publishes[0].message);
}

static void test_publish_event_requires_a_connection(void)
{
	cJSON *document;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);

	/* The event that failed is not lost: the next one carries the sequence
	 * number the refused one would have had, and the session keeps counting
	 * across the reconnect. */
	mqtt_app_mock_simulate_connect();
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	document = published_document(NODERED_EVENT_TOPIC);
	assert_number_member(document, "seq", 1);
	assert_string_member(document, "event_id", "b007c0de-1");
	cJSON_Delete(document);

	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	document = cJSON_Parse(mock_publishes[mock_publish_count - 1].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "seq", 2);
	assert_string_member(document, "event_id", "b007c0de-2");
	cJSON_Delete(document);
}

/* ------------------------------------------------------------------------- */
/* Allocation failures while a document is built                             */
/* ------------------------------------------------------------------------- */

/* The documents of the contract are built with cJSON, so a document whose
 * members could not all be allocated is a document the schema refuses. The
 * hooks below let the suite refuse one chosen allocation of a builder: the
 * allocation at `s_alloc_fail_at`, counted from 0, answers NULL and every
 * other one succeeds, which is how a device runs out of memory at the peak of
 * a document - the heap is contiguous again for the next member. */
static int s_alloc_fail_at = -1;

static void *budgeted_malloc(size_t size)
{
	if (s_alloc_fail_at == 0) {
		s_alloc_fail_at = -1;
		return NULL;
	}
	if (s_alloc_fail_at > 0) {
		s_alloc_fail_at--;
	}
	return malloc(size);
}

static void budgeted_free(void *pointer)
{
	free(pointer);
}

/* Refuse the @p index-th allocation from here on; -1 restores the default
 * allocator. The memory of a document is allocated and released with the same
 * functions, so a hook restored before the document is freed is safe. */
static void use_alloc_failure(int index)
{
	cJSON_Hooks hooks;

	s_alloc_fail_at = index;
	if (index < 0) {
		cJSON_InitHooks(NULL);
		return;
	}
	hooks.malloc_fn = budgeted_malloc;
	hooks.free_fn = budgeted_free;
	cJSON_InitHooks(&hooks);
}

static void test_event_is_refused_whole_when_a_member_cannot_be_built(void)
{
	cJSON *document;
	uint32_t seq = 0u;
	int refused;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	use_uptime(1234u);

	/* The event document is built within the largest index below, so each of
	 * its allocations is refused in turn, one per publication. */
	for (refused = 0; refused <= 60; refused++) {
		hq_integration_result_t result;

		mock_publish_count = 0;
		use_alloc_failure(refused);
		result = hq_integration_publish_event("reader", "tag_detected",
						     "{\"uid\":\"04a1b2c3\"}");
		use_alloc_failure(-1);

		if (result != HQ_INTEGRATION_OK) {
			/* A refusal, whether the allocation failed in the document
			 * or while the `data` argument was parsed (a parse that
			 * cannot tell a missing byte from a missing block). */
			TEST_ASSERT_TRUE_MESSAGE(
				result == HQ_INTEGRATION_ERR_NO_RESOURCE ||
					result ==
						HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
				"a failed allocation is reported, not published");
			/* Nothing partial reached the wire, and the sequence number
			 * of the refused event was not spent: the next event
			 * carries the one it would have had. */
			TEST_ASSERT_EQUAL_INT(
				0, count_publishes_on(NODERED_EVENT_TOPIC));
			continue;
		}

		seq++;
		TEST_ASSERT_EQUAL_INT(1,
				      count_publishes_on(NODERED_EVENT_TOPIC));
		document = published_document(NODERED_EVENT_TOPIC);
		assert_number_member(document, "v", 1);
		assert_number_member(document, "seq", seq);
		assert_members_present(document, k_event_payload_required,
				       sizeof(k_event_payload_required) /
					 sizeof(k_event_payload_required[0]));
		assert_members_are_known(document, k_event_payload_members,
					 sizeof(k_event_payload_members) /
						 sizeof(k_event_payload_members[0]));
		cJSON_Delete(document);
	}

	/* The event is published whole as soon as the one refused allocation is
	 * past the end of the document. */
	TEST_ASSERT_TRUE(seq > 0u);
}

static void test_event_sequence_is_not_wrapped_to_the_first_event(void)
{
	hq_integration_status_t status;
	cJSON *document;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	/* The end of the 32-bit counter: the event numbered 4294967295 is the
	 * last one of the boot and the next publication is refused. Wrapping
	 * would number it 1 again, and a consumer that de-duplicates on
	 * `event_id` would drop it as the first event of this boot. */
	nodered_integration_set_event_seq(UINT32_MAX - 1u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	document = published_document(NODERED_EVENT_TOPIC);
	assert_number_member(document, "seq", 4294967295);
	assert_string_member(document, "event_id", "b007c0de-4294967295");
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(NODERED_EVENT_TOPIC));

	/* The refusal is the last error of the session the caller reads. */
	status = status_snapshot();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      status.last_error);
}

/* ------------------------------------------------------------------------- */
/* health: the health_payload of the contract                                */
/* ------------------------------------------------------------------------- */

/* The members `health_payload` of contracts/mqtt.asyncapi.yaml declares. */
static const char *const k_health_payload_members[] = {
	"v", "ts", "uptime_ms", "reconnects", "free_heap_bytes", "fw_version",
	"rssi_dbm"
};

/* The members the health schema requires. */
static const char *const k_health_payload_required[] = {
	"v", "ts", "uptime_ms", "reconnects"
};

/* Inject a free heap of @p bytes, or none with false (the host build). */
static volatile bool s_heap_available;
static volatile uint32_t s_heap_bytes;
static volatile bool s_heap_park_armed;
static volatile bool s_heap_parked;
static volatile bool s_heap_release;

static bool fake_free_heap_bytes(uint32_t *out_bytes)
{
	if (s_heap_park_armed && !s_heap_parked) {
		s_heap_parked = true;
		while (!s_heap_release) {
			(void)osal_task_delay_ms(5u);
		}
	}
	if (!s_heap_available) {
		return false;
	}
	*out_bytes = s_heap_bytes;
	return true;
}

static void use_free_heap(bool available, uint32_t bytes)
{
	s_heap_available = available;
	s_heap_bytes = bytes;
	nodered_integration_set_free_heap_source(fake_free_heap_bytes);
}

/* Fault injection of the health timer calls. The host timer start always
 * succeeds and its delete only fails from the timer's own callback, so a
 * failing start or a failing delete while the fault is armed is injected
 * through the component's test-only sources. */
static volatile int s_timer_start_calls;
static volatile bool s_timer_start_fault;
static volatile int s_timer_delete_calls;
static volatile int s_timer_delete_failures_left;
static volatile bool s_timer_delete_fault;
static volatile bool s_callback_deinit_armed;
static volatile bool s_callback_deinit_called;

static osal_status_t fake_timer_start(osal_timer_id_t timer_id,
				      uint32_t timeout_ms)
{
	s_timer_start_calls++;
	if (s_timer_start_fault) {
		return OSAL_TIMER_ERR_INTERNAL;
	}
	return osal_timer_start(timer_id, timeout_ms);
}

static osal_status_t fake_timer_delete(osal_timer_id_t timer_id,
				       uint32_t timeout_ms)
{
	s_timer_delete_calls++;
	if (s_timer_delete_fault) {
		return OSAL_TIMER_ERR_INTERNAL;
	}
	if (s_timer_delete_failures_left > 0) {
		s_timer_delete_failures_left--;
		return OSAL_TIMER_ERR_INTERNAL;
	}
	return osal_timer_delete(timer_id, timeout_ms);
}

static bool deinit_from_callback_free_heap(uint32_t *out_bytes)
{
	if (s_callback_deinit_armed && !s_callback_deinit_called) {
		hq_integration_deinit();
		s_callback_deinit_called = true;
	}
	*out_bytes = 4096u;
	return true;
}

static void test_health_payload_reports_uptime_and_reconnects(void)
{
	cJSON *document;

	/* No timer: the document is published by the call below. */
	nodered_integration_set_health_period_s(0u);
	use_free_heap(false, 0u);
	use_uptime(1234u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());

	/* device_health is QoS 0 and never retained. */
	TEST_ASSERT_EQUAL_INT(1, count_publishes_on(NODERED_HEALTH_TOPIC));
	TEST_ASSERT_EQUAL_STRING(NODERED_HEALTH_TOPIC,
				 mock_publishes[0].topic);
	TEST_ASSERT_EQUAL_INT(0, mock_publishes[0].qos);
	TEST_ASSERT_FALSE(mock_publishes[0].retain);

	document = published_document(NODERED_HEALTH_TOPIC);
	assert_number_member(document, "v", 1);
	assert_number_member(document, "ts", 1234);
	assert_number_member(document, "uptime_ms", 1234);
	assert_number_member(document, "reconnects", 0);
	/* The host platform reports no heap, so the member is left out. */
	TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(document,
							 "free_heap_bytes"));
	assert_members_present(document, k_health_payload_required,
			       sizeof(k_health_payload_required) /
				       sizeof(k_health_payload_required[0]));
	assert_members_are_known(document, k_health_payload_members,
				 sizeof(k_health_payload_members) /
					 sizeof(k_health_payload_members[0]));
	cJSON_Delete(document);

	/* Every reconnect is counted; the uptime and the clock keep running. */
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();
	use_uptime(5000u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());
	document = cJSON_Parse(mock_publishes[mock_publish_count - 1].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "ts", 5000);
	assert_number_member(document, "uptime_ms", 5000);
	assert_number_member(document, "reconnects", 1);
	cJSON_Delete(document);

	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());
	document = cJSON_Parse(mock_publishes[mock_publish_count - 1].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "reconnects", 2);
	cJSON_Delete(document);

	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_CONNECTED,
			      nodered_integration_publish_health());
}

static void test_health_reports_the_free_heap_when_the_platform_offers_it(void)
{
	cJSON *document;

	nodered_integration_set_health_period_s(0u);
	use_free_heap(true, 184320u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());

	document = published_document(NODERED_HEALTH_TOPIC);
	assert_number_member(document, "free_heap_bytes", 184320);
	assert_members_are_known(document, k_health_payload_members,
				 sizeof(k_health_payload_members) /
					 sizeof(k_health_payload_members[0]));
	cJSON_Delete(document);
}

static void test_health_is_published_periodically(void)
{
	cJSON *document = NULL;
	uint32_t waited_ms = 0;
	int index = -1;

	/* One second instead of the configured period: the test waits for the
	 * timer instead of firing the publication itself. */
	nodered_integration_set_health_period_s(1u);
	use_free_heap(false, 0u);
	use_uptime(2000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	/* The timer thread counts the publication before it has filled the record
	 * in, so a message is accepted only once it parses as a document. */
	while (document == NULL && waited_ms < 5000u) {
		index = find_publish(NODERED_HEALTH_TOPIC, 0);
		if (index >= 0) {
			document = cJSON_Parse(mock_publishes[index].message);
		}
		if (document == NULL) {
			(void)osal_task_delay_ms(25u);
			waited_ms += 25u;
		}
	}
	TEST_ASSERT_NOT_NULL_MESSAGE(document, "the health timer never fired");

	TEST_ASSERT_EQUAL_INT(0, mock_publishes[index].qos);
	TEST_ASSERT_FALSE(mock_publishes[index].retain);
	assert_number_member(document, "v", 1);
	assert_number_member(document, "uptime_ms", 2000);
	assert_number_member(document, "reconnects", 0);
	assert_members_are_known(document, k_health_payload_members,
				 sizeof(k_health_payload_members) /
					 sizeof(k_health_payload_members[0]));
	cJSON_Delete(document);

	/* The timer stops with the session: no publication arrives afterwards. */
	hq_integration_deinit();
	mock_publish_count = 0;
	(void)osal_task_delay_ms(1500u);
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(NODERED_HEALTH_TOPIC));
}

static void test_health_period_zero_publishes_nothing(void)
{
	nodered_integration_set_health_period_s(0u);
	use_free_heap(false, 0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	/* 0 switches the periodic publication off entirely. */
	(void)osal_task_delay_ms(1200u);
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(NODERED_HEALTH_TOPIC));
}

static void deinit_from_task(void *arg)
{
	(void)arg;
	hq_integration_deinit();
}

static void test_deinit_waits_for_a_running_health_publication_and_reinit_is_consistent(
	void)
{
	osal_task_id_t deinit_task;
	cJSON *document;
	uint32_t waited_ms = 0;
	int index;

	nodered_integration_set_health_period_s(1u);
	use_free_heap(true, 184320u);
	s_heap_park_armed = true;
	s_heap_parked = false;
	s_heap_release = false;
	use_uptime(2000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	/* Wait until the timer callback is inside the publication, parked in
	 * the free-heap source before the document is published. */
	for (waited_ms = 0; !s_heap_parked && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_heap_parked,
				 "the health timer never published");

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&deinit_task, "health_deinit",
				 deinit_from_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	(void)osal_task_delay_ms(150u);
	/* deinit must not return while the publication is still running. */
	TEST_ASSERT_EQUAL_INT(0, mock_deinit_count);

	s_heap_release = true;
	for (waited_ms = 0; mock_deinit_count < 1 && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_EQUAL_INT_MESSAGE(1, mock_deinit_count,
				      "deinit did not finish after the publication");

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(deinit_task));
	s_heap_park_armed = false;

	/* The timer of the old session is gone. */
	mock_publish_count = 0;
	(void)osal_task_delay_ms(1200u);
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(NODERED_HEALTH_TOPIC));

	/* A new session starts clean and its timer publishes a consistent
	 * health document: reconnects counts only this session. */
	nodered_integration_set_health_period_s(1u);
	use_free_heap(true, 123456u);
	use_uptime(6000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	document = NULL;
	for (waited_ms = 0; document == NULL && waited_ms < 5000u;
	     waited_ms += 25u) {
		index = find_publish(NODERED_HEALTH_TOPIC, 0);
		if (index >= 0) {
			document = cJSON_Parse(mock_publishes[index].message);
		}
		if (document == NULL) {
			(void)osal_task_delay_ms(25u);
		}
	}
	TEST_ASSERT_NOT_NULL_MESSAGE(document,
				     "the re-initialized health timer never fired");
	assert_number_member(document, "v", 1);
	assert_number_member(document, "uptime_ms", 6000);
	assert_number_member(document, "reconnects", 0);
	assert_number_member(document, "free_heap_bytes", 123456);
	assert_members_are_known(document, k_health_payload_members,
				 sizeof(k_health_payload_members) /
					 sizeof(k_health_payload_members[0]));
	cJSON_Delete(document);
}

/* A health snapshot pairs its uptime with the clock state of one point in
 * time: a heartbeat committed after the sample is either entirely present or
 * entirely absent, never a newer heartbeat with an older uptime. */
static void
test_health_snapshot_beside_a_heartbeat_in_flight_stays_one_point_in_time(void)
{
	osal_task_id_t writer;
	cJSON *document;
	uint32_t waited_ms;

	nodered_integration_set_health_period_s(0u);
	use_free_heap(false, 0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	nodered_integration_note_controller_heartbeat(1766000000000ull);
	use_uptime(2000u);

	s_heartbeat_park_armed = true;
	s_heartbeat_parked = false;
	s_heartbeat_release = false;
	s_heartbeat_finished = false;
	nodered_integration_set_uptime_source(parking_uptime_ms);
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&writer, "health_hb_writer",
				 write_controller_heartbeat_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (waited_ms = 0; !s_heartbeat_parked && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_heartbeat_parked,
				 "the heartbeat writer never sampled");

	/* The heartbeat has sampled but not committed: the health snapshot
	 * carries the first heartbeat and the uptime of its own sample. */
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());
	document = cJSON_Parse(mock_publishes[mock_publish_count - 1].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "ts", 1766000001000LL);
	assert_number_member(document, "uptime_ms", 2000);
	cJSON_Delete(document);

	s_heartbeat_release = true;
	for (waited_ms = 0; !s_heartbeat_finished && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_heartbeat_finished,
				 "the heartbeat writer never committed");

	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());
	document = cJSON_Parse(mock_publishes[mock_publish_count - 1].message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "ts", 1766000100000LL);
	assert_number_member(document, "uptime_ms", 2000);
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(writer));
	s_heartbeat_park_armed = false;
}

static void test_deinit_retries_a_failed_health_timer_delete_until_it_clears(
	void)
{
	osal_task_id_t deinit_task;
	cJSON *document;
	uint32_t waited_ms;

	nodered_integration_set_health_period_s(10u);
	use_free_heap(false, 0u);
	use_uptime(2000u);
	s_timer_delete_calls = 0;
	s_timer_delete_fault = true;
	nodered_integration_set_health_timer_delete_source(fake_timer_delete);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&deinit_task, "health_deinit_fail",
				 deinit_from_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));

	/* The delete keeps failing: deinit must wait and must not tear the
	 * session down (no availability change, no transport release). */
	for (waited_ms = 0; s_timer_delete_calls < 2 && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_GREATER_OR_EQUAL_INT(2, s_timer_delete_calls);
	TEST_ASSERT_EQUAL_INT(0, mock_deinit_count);
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(NODERED_AVAILABILITY_TOPIC));

	/* Once the fault clears the same delete completes and so does the
	 * teardown. */
	s_timer_delete_fault = false;
	for (waited_ms = 0; mock_deinit_count < 1 && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);
	TEST_ASSERT_EQUAL_INT(1,
			      count_publishes_on(NODERED_AVAILABILITY_TOPIC));
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(deinit_task));

	/* The next session starts clean. */
	nodered_integration_set_health_period_s(10u);
	use_free_heap(true, 123456u);
	use_uptime(6000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      nodered_integration_publish_health());
	document = published_document(NODERED_HEALTH_TOPIC);
	assert_number_member(document, "uptime_ms", 6000);
	assert_number_member(document, "free_heap_bytes", 123456);
	cJSON_Delete(document);
}

static void
test_start_failure_followed_by_a_delete_failure_keeps_the_timer_for_deinit(
	void)
{
	cJSON *document = NULL;
	uint32_t waited_ms = 0;
	int index = -1;

	nodered_integration_set_health_period_s(10u);
	use_free_heap(false, 0u);
	use_uptime(2000u);
	s_timer_start_calls = 0;
	s_timer_delete_calls = 0;
	s_timer_start_fault = true;
	s_timer_delete_failures_left = 1;
	nodered_integration_set_health_timer_start_source(fake_timer_start);
	nodered_integration_set_health_timer_delete_source(fake_timer_delete);

	/* The timer is allocated and started, start fails and the cleanup
	 * delete fails too: the handle and the allocated flag are kept. */
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(1, s_timer_start_calls);
	TEST_ASSERT_EQUAL_INT(1, s_timer_delete_calls);

	/* A later deinit finishes the orphan instead of leaking it. */
	mock_publish_count = 0;
	hq_integration_deinit();
	TEST_ASSERT_EQUAL_INT(2, s_timer_delete_calls);
	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);

	/* The next init still creates its own timer, and its deinit deletes it. */
	s_timer_start_fault = false;
	nodered_integration_set_health_period_s(1u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(2, s_timer_start_calls);
	mock_publish_count = 0;
	while (document == NULL && waited_ms < 5000u) {
		index = find_publish(NODERED_HEALTH_TOPIC, 0);
		if (index >= 0) {
			document = cJSON_Parse(mock_publishes[index].message);
		}
		if (document == NULL) {
			(void)osal_task_delay_ms(25u);
			waited_ms += 25u;
		}
	}
	TEST_ASSERT_NOT_NULL_MESSAGE(document,
				     "the next session's health timer never fired");
	cJSON_Delete(document);

	hq_integration_deinit();
	TEST_ASSERT_EQUAL_INT(3, s_timer_delete_calls);
	TEST_ASSERT_EQUAL_INT(2, mock_deinit_count);
}

static void
test_deinit_from_the_health_callback_is_refused_and_keeps_the_session(void)
{
	uint32_t waited_ms;

	nodered_integration_set_health_period_s(1u);
	s_callback_deinit_armed = true;
	s_callback_deinit_called = false;
	nodered_integration_set_free_heap_source(deinit_from_callback_free_heap);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	for (waited_ms = 0; !s_callback_deinit_called && waited_ms < 5000u;
	     waited_ms += 25u) {
		(void)osal_task_delay_ms(25u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_callback_deinit_called,
				 "the health callback never ran");

	/* The refused delete kept the timer and tore nothing down. */
	TEST_ASSERT_EQUAL_INT(0, mock_deinit_count);
	TEST_ASSERT_EQUAL_INT(0, count_publishes_on(NODERED_AVAILABILITY_TOPIC));
	TEST_ASSERT_TRUE(status_snapshot().initialized);

	/* From a task context the same timer is deleted and the session ends. */
	s_callback_deinit_armed = false;
	nodered_integration_set_free_heap_source(NULL);
	hq_integration_deinit();
	TEST_ASSERT_EQUAL_INT(1, mock_deinit_count);
}

/* ------------------------------------------------------------------------- */
/* Child devices                                                             */
/* ------------------------------------------------------------------------- */

#define NODERED_CHILD_ID "node_a"
#define NODERED_SECOND_CHILD_ID "node_b"
#define NODERED_CHILD_META_TOPIC(id) \
	"hq/v1/" NODERED_DEFAULT_SITE "/" id "/meta"
#define NODERED_CHILD_AVAILABILITY_TOPIC(id) \
	"hq/v1/" NODERED_DEFAULT_SITE "/" id "/availability"
#define NODERED_CHILD_STATE_TOPIC(id) \
	"hq/v1/" NODERED_DEFAULT_SITE "/" id "/state"
#define NODERED_CHILD_EVENT_TOPIC(id) \
	"hq/v1/" NODERED_DEFAULT_SITE "/" id "/event"
#define NODERED_CHILD_COMMAND_TOPIC(id, name) \
	"hq/v1/" NODERED_DEFAULT_SITE "/" id "/cmd/" name
#define NODERED_CHILD_COMMAND_RESULT_TOPIC(id, name) \
	NODERED_CHILD_COMMAND_TOPIC(id, name) "/res"
#define NODERED_CHILD_META_ENTITIES                                         \
	"[{\"id\":\"out1\",\"type\":\"output\",\"name\":\"Output 1\"}]"

/* How long a case waits for the deferred retry timer to hand a pending
 * document over: the timer retries every fraction of a second, so this only
 * has to cover a scheduler hiccup of the host. */
#define NODERED_RETRY_WAIT_MS 5000u

static const hq_integration_entity_t k_child_entities[] = {
	{ .id = "out1",
	  .name = "Output 1",
	  .kind = HQ_INTEGRATION_ENTITY_LIGHT,
	  .state_path = "out1.on",
	  .command = "out1.set" },
};

static hq_integration_child_t make_child(const char *id, const char *name)
{
	hq_integration_child_t child;

	memset(&child, 0, sizeof(child));
	child.id = id;
	child.name = name;
	child.entities = k_child_entities;
	child.entity_count = 1;
	child.device_type = NODERED_DEVICE_TYPE;
	child.contract_rev = NODERED_CONTRACT_REV;
	child.fw_version = NODERED_FW_VERSION;
	child.meta_entities_json = NODERED_CHILD_META_ENTITIES;
	return child;
}

/** Index of the first publication on @p topic with exactly @p payload. */
static int find_publish_payload(const char *topic, const char *payload,
				int start)
{
	mock_publish_record_t record;

	for (int index = start; index < mock_publish_count; index++) {
		if (!mqtt_app_mock_publish_at(index, &record)) {
			break;
		}
		if (strcmp(record.topic, topic) == 0 &&
		    strcmp(record.message, payload) == 0) {
			return index;
		}
	}

	return -1;
}

static void deliver_child_command(const char *device_id, const char *name,
				  const char *payload)
{
	char topic[160];

	(void)snprintf(topic, sizeof(topic), "hq/v1/" NODERED_DEFAULT_SITE
		       "/%s/cmd/%s",
		       device_id, name);
	mqtt_app_mock_deliver_message(topic, payload, strlen(payload));
}

typedef struct {
	unsigned calls;
	char device_id[48];
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1u];
	char payload[256];
	hq_integration_command_result_t result;
	const char *response;
} child_command_recorder_t;

static child_command_recorder_t s_child_command;

static hq_integration_command_result_t
record_child_command(const char *device_id,
		     const hq_integration_command_t *command,
		     char *response_json, size_t response_size, void *user_data)
{
	child_command_recorder_t *recorder = user_data;

	recorder->calls++;
	(void)snprintf(recorder->device_id, sizeof(recorder->device_id), "%s",
		       device_id);
	(void)snprintf(recorder->name, sizeof(recorder->name), "%s",
		       command->name);
	(void)snprintf(recorder->payload, sizeof(recorder->payload), "%s",
		       command->payload_json);
	if (recorder->result != HQ_INTEGRATION_COMMAND_UNHANDLED &&
	    recorder->response != NULL) {
		(void)snprintf(response_json, response_size, "%s",
			       recorder->response);
	}

	return recorder->result;
}

/* A gateway with only a child handler still hears its own commands. */
static void test_a_command_without_a_handler_is_answered_unknown_command(void)
{
	child_command_recorder_t child = { 0 };
	int base;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command, &child));

	base = mock_publish_count;
	deliver_command("out1.set", command_envelope("cmd-5", "corr-5", "{}"));

	TEST_ASSERT_EQUAL_UINT(0u, child.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	assert_command_result(&mock_publishes[base], "corr-5", false,
			      "unknown_command");
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_child_command(NULL, NULL));
}

/* Init a session whose handler defers, at uptime 1000, and deliver one
 * command. Returns the number of publications before its result. */
static int defer_one_command(void)
{
	int base;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	s_command.result = HQ_INTEGRATION_COMMAND_DEFERRED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	base = mqtt_app_mock_publish_count();
	deliver_command("out1.set",
			command_envelope("cmd-slow", "corr-slow", "{}"));
	TEST_ASSERT_NOT_NULL(s_command.defer_token);
	TEST_ASSERT_EQUAL_INT(base, mqtt_app_mock_publish_count());
	return base;
}

static void test_a_deferred_command_not_completed_in_time_is_answered_timeout(
	void)
{
	mock_publish_record_t record;
	void *late_token;
	int base = defer_one_command();

	late_token = s_command.defer_token;
	use_uptime(1000u + CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS - 1u);
	(void)osal_task_delay_ms(100u);
	TEST_ASSERT_EQUAL_INT(base, mqtt_app_mock_publish_count());

	/* No further call: the timer of the session answers. */
	use_uptime(1000u + CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS);
	for (unsigned waited = 0u;
	     waited < 2000u && mqtt_app_mock_publish_count() == base;
	     waited += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_EQUAL_INT(base + 1, mqtt_app_mock_publish_count());
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(base, &record));
	assert_command_result(&record, "corr-slow", false, "timeout");

	/* The redelivery repeats the answer instead of running the command. */
	deliver_command("out1.set",
			command_envelope("cmd-slow", "corr-again", "{}"));
	TEST_ASSERT_EQUAL_UINT(1u, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 2, mqtt_app_mock_publish_count());
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(base + 1, &record));
	assert_command_result(&record, "corr-again", false, "timeout");

	/* The late completion is ignored, and does not complete the command
	 * deferred after it. */
	deliver_command("out1.set",
			command_envelope("cmd-next", "corr-next", "{}"));
	TEST_ASSERT_TRUE(late_token != s_command.defer_token);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_deferred_result(
			late_token, HQ_INTEGRATION_COMMAND_ACCEPTED, "{}"));
	TEST_ASSERT_EQUAL_INT(base + 2, mqtt_app_mock_publish_count());
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_deferred_result(
			s_command.defer_token, HQ_INTEGRATION_COMMAND_ACCEPTED,
			"{}"));
	TEST_ASSERT_EQUAL_INT(base + 3, mqtt_app_mock_publish_count());
}

/* The deadline holds at the completion itself, whether or not the timer ran. */
static void test_a_completion_after_the_deadline_is_ignored(void)
{
	mock_publish_record_t record;
	int base = defer_one_command();

	use_uptime(1000u + CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_deferred_result(
			s_command.defer_token, HQ_INTEGRATION_COMMAND_ACCEPTED,
			"{}"));
	TEST_ASSERT_EQUAL_INT(base + 1, mqtt_app_mock_publish_count());
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(base, &record));
	assert_command_result(&record, "corr-slow", false, "timeout");
}

/* A completion the session cannot carry keeps its token and can be repeated. */
static void test_a_completion_without_a_session_can_be_repeated(void)
{
	mock_publish_record_t record;
	int base = defer_one_command();
	int sent;

	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_CONNECTED,
		hq_integration_publish_deferred_result(
			s_command.defer_token, HQ_INTEGRATION_COMMAND_ACCEPTED,
			"{\"code\":\"ok\"}"));
	TEST_ASSERT_EQUAL_INT(base, mqtt_app_mock_publish_count());
	mqtt_app_mock_simulate_connect();
	sent = mqtt_app_mock_publish_count();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_deferred_result(
			s_command.defer_token, HQ_INTEGRATION_COMMAND_ACCEPTED,
			"{\"code\":\"ok\"}"));
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(sent, &record));
	assert_command_result(&record, "corr-slow", true, "ok");
}

/* Without a repeat the deadline publishes the completion, not `timeout`. */
static void test_a_held_completion_is_published_at_the_deadline(void)
{
	mock_publish_record_t record;
	int sent;

	(void)defer_one_command();
	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_CONNECTED,
		hq_integration_publish_deferred_result(
			s_command.defer_token, HQ_INTEGRATION_COMMAND_ACCEPTED,
			"{\"code\":\"ok\"}"));
	mqtt_app_mock_simulate_connect();
	use_uptime(1000u + CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS);
	(void)osal_task_delay_ms(200u);
	sent = mqtt_app_mock_publish_count();
	deliver_command("out1.set",
			command_envelope("cmd-slow", "corr-again", "{}"));
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(sent, &record));
	assert_command_result(&record, "corr-again", true, "ok");
	TEST_ASSERT_EQUAL_UINT(1u, s_command.calls);
}

static void complete_ok(void *token, const char *response,
			hq_integration_result_t expected)
{
	TEST_ASSERT_EQUAL_INT(
		expected, hq_integration_publish_deferred_result(
				  token, HQ_INTEGRATION_COMMAND_ACCEPTED,
				  response));
}

/* Two commands ran; the session drops and only the first completion is offered,
 * as a caller that stops at the first refusal does. */
static void test_an_outage_neither_loses_nor_falsifies_a_result(void)
{
	mock_publish_record_t record;
	void *first;
	void *second;
	int sent;

	(void)defer_one_command();
	first = s_command.defer_token;
	deliver_command("out1.set",
			command_envelope("cmd-b", "corr-b", "{}"));
	second = s_command.defer_token;

	mqtt_app_mock_simulate_remote_disconnect();
	sent = mqtt_app_mock_publish_count();
	complete_ok(first, "{\"code\":\"ok\"}",
		    HQ_INTEGRATION_ERR_NOT_CONNECTED);
	use_uptime(1000u + 2u * CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS);
	(void)osal_task_delay_ms(200u);
	/* Nothing is handed to the dead session. */
	TEST_ASSERT_EQUAL_INT(sent, mqtt_app_mock_publish_count());

	mqtt_app_mock_simulate_connect();
	/* The overdue held completion leaves before the announcements. */
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(sent, &record));
	assert_command_result(&record, "corr-slow", true, "ok");

	sent = mqtt_app_mock_publish_count();
	complete_ok(second, "{\"code\":\"ok\"}", HQ_INTEGRATION_OK);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(sent, &record));
	assert_command_result(&record, "corr-b", true, "ok");

	deliver_command("out1.set",
			command_envelope("cmd-b", "corr-b-again", "{}"));
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(sent + 1, &record));
	assert_command_result(&record, "corr-b-again", true, "ok");
	TEST_ASSERT_EQUAL_UINT(2u, s_command.calls);
}

/* A command nobody completes is still answered, one deadline after the
 * reconnect. */
static void test_an_uncompleted_command_times_out_after_the_reconnect(void)
{
	mock_publish_record_t record;
	const uint32_t reconnect =
		1000u + 2u * CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS;
	int sent;

	(void)defer_one_command();
	mqtt_app_mock_simulate_remote_disconnect();
	use_uptime(reconnect);
	mqtt_app_mock_simulate_connect();
	sent = mqtt_app_mock_publish_count();
	use_uptime(reconnect + CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS);
	deliver_command("out1.set",
			command_envelope("cmd-slow", "corr-again", "{}"));
	/* The deadline's answer, then the one of the redelivery. */
	for (unsigned waited = 0u;
	     waited < 2000u && mqtt_app_mock_publish_count() < sent + 2;
	     waited += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(sent, &record));
	assert_command_result(&record, "corr-slow", false, "timeout");
}

/* The repeat of a held completion is not overtaken by its own deadline. */
static void test_a_held_completion_repeated_after_its_deadline_succeeds(void)
{
	(void)defer_one_command();
	/* The transport refuses the result while the session is up. */
	mqtt_app_mock_set_publish_budget(0);
	complete_ok(s_command.defer_token, "{}", HQ_INTEGRATION_ERR_TRANSPORT);
	use_uptime(1000u + CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS);
	/* Its deadline passes with the queue still full: it stays. */
	(void)osal_task_delay_ms(200u);
	mqtt_app_mock_set_publish_budget(-1);
	complete_ok(s_command.defer_token, "{}", HQ_INTEGRATION_OK);
}

/* Remove a child whose clears stay unacknowledged. */
static void remove_child_with_pending_clears(hq_integration_child_t *child)
{
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(child));
	mqtt_app_mock_set_hold_pubacks(true);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(3, mqtt_app_mock_tracked_in_use());
}

static void test_a_revived_child_releases_its_tracked_clears(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");

	remove_child_with_pending_clears(&child);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(0, mqtt_app_mock_tracked_in_use());
}

static void test_a_restarted_removal_releases_its_sibling_tickets(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");

	remove_child_with_pending_clears(&child);
	mqtt_app_mock_lose_oldest_tracked();
	/* Any call pumps the tombstone, which starts its cleanup over. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_state(NODERED_STATE_DOCUMENT));
	(void)osal_task_delay_ms(200u);
	TEST_ASSERT_EQUAL_INT(3, mqtt_app_mock_tracked_in_use());
}

static void test_child_calls_require_initialization(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NOT_INITIALIZED,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_INITIALIZED,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_INITIALIZED,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_INITIALIZED,
		hq_integration_publish_child_event(NODERED_CHILD_ID, "out1",
						   "activated", "{}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_INITIALIZED,
		hq_integration_on_child_command(record_child_command, NULL));
}

static void test_child_registration_is_validated_and_bounded(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	hq_integration_child_t other;
	char id[16];

	TEST_ASSERT_TRUE(init_integration());

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(NULL));
	other = child;
	other.id = NODERED_DEVICE_ID; /* the gateway's own id */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));
	other = child;
	other.id = "Bad Id";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));
	other = child;
	other.name = "";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));
	other = child;
	other.entities = NULL;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));
	other = child;
	other.meta_entities_json = "not json";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&other));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&child)); /* duplicate */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_remove_child("nobody"));

	for (unsigned i = 1; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		(void)snprintf(id, sizeof(id), "node_%u", i);
		other = child;
		other.id = id;
		TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
				      hq_integration_add_child(&other));
	}
	other.id = "one_too_many";
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      hq_integration_add_child(&other));

	/* Removing one frees the slot for another child. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child("node_1"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&other));
}

static void test_child_is_its_own_device_with_meta_availability_and_state(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	cJSON *document;
	cJSON *entities;
	int meta_index;
	int availability_index;
	int availability_next;
	int state_index;
	int event_index;
	mock_publish_record_t record;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	meta_index = find_publish(NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID),
				  0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, meta_index, "the child published its meta document");
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_mock_publish_at(meta_index, &record),
				 "child meta record");
	TEST_ASSERT_TRUE_MESSAGE(record.retain, "child meta is retained");
	TEST_ASSERT_EQUAL_INT(1, record.qos);

	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "v", 1);
	assert_string_member(document, "device_type", NODERED_DEVICE_TYPE);
	assert_string_member(document, "contract_rev", NODERED_CONTRACT_REV);
	assert_string_member(document, "fw_version", NODERED_FW_VERSION);
	assert_string_member(document, "name", "Node A");
	assert_string_member(document, "via", NODERED_DEVICE_ID);
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsArray(entities));
	TEST_ASSERT_EQUAL_INT(1, cJSON_GetArraySize(entities));
	cJSON_Delete(document);

	/* A fresh child starts offline, until the fieldbus says otherwise. */
	availability_index =
		find_publish(NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			     0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, availability_index,
		"the child published its availability document");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(availability_index,
						  &record));
	TEST_ASSERT_EQUAL_STRING("offline", record.message);
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_LESS_THAN_MESSAGE(availability_index, meta_index,
				      "child meta comes before availability");

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	availability_next =
		find_publish(NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			     availability_index + 1);
	TEST_ASSERT_GREATER_OR_EQUAL(0, availability_next);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(availability_next, &record));
	TEST_ASSERT_EQUAL_STRING("online", record.message);
	TEST_ASSERT_TRUE(record.retain);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));
	state_index =
		find_publish(NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, state_index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(state_index, &record));
	TEST_ASSERT_TRUE(record.retain);
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "v", 1);
	assert_number_member(document, "ts", 1000);
	TEST_ASSERT_TRUE(cJSON_IsFalse(
		cJSON_GetObjectItemCaseSensitive(document, "failsafe")));
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsObject(entities));
	TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
		cJSON_GetObjectItemCaseSensitive(entities, "out1"), "on")));
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_event(NODERED_CHILD_ID, "out1",
						   "activated",
						   "{\"level\":42}"));
	event_index =
		find_publish(NODERED_CHILD_EVENT_TOPIC(NODERED_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, event_index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(event_index, &record));
	TEST_ASSERT_EQUAL_INT(1, record.qos);
	TEST_ASSERT_FALSE(record.retain);
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "seq", 1);
	assert_string_member(document, "event_id", "b007c0de-1");
	assert_string_member(document, "entity", "out1");
	assert_string_member(document, "name", "activated");
	cJSON_Delete(document);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_set_child_online("nobody", true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_child_state("nobody", "{}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_child_event("nobody", "out1", "activated",
						   NULL));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_child_state(NODERED_CHILD_ID, "[]"));
}

static void test_unsupported_child_has_empty_entities_and_meta_flag(void)
{
	hq_integration_child_t child =
		make_child("node-12345678-12345678-12345678-1234", "Node 1");
	mock_publish_record_t record;
	cJSON *document;
	cJSON *entities;
	int index;

	child.entities = NULL;
	child.entity_count = 0u;
	child.meta_entities_json = "[]";
	child.unsupported = true;
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	index = find_publish(
		NODERED_CHILD_META_TOPIC("node-12345678-12345678-12345678-1234"), 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
		document, "unsupported")));
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsArray(entities));
	TEST_ASSERT_EQUAL_INT(0, cJSON_GetArraySize(entities));
	cJSON_Delete(document);
}

static void test_child_of_another_revision_says_so_in_meta(void)
{
	hq_integration_child_t child =
		make_child("node-12345678-12345678-12345678-1234", "Node 1");
	mock_publish_record_t record;
	cJSON *document;
	cJSON *entities;
	int index;

	child.revision_mismatch = true;
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	index = find_publish(
		NODERED_CHILD_META_TOPIC("node-12345678-12345678-12345678-1234"), 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
		document, "revision_mismatch")));
	entities = cJSON_GetObjectItemCaseSensitive(document, "entities");
	TEST_ASSERT_TRUE(cJSON_IsArray(entities));
	TEST_ASSERT_GREATER_THAN_INT(0, cJSON_GetArraySize(entities));
	cJSON_Delete(document);
}

static void test_children_are_reannounced_after_a_reconnect(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	hq_integration_child_t second =
		make_child(NODERED_SECOND_CHILD_ID, "Node B");
	mock_publish_record_t record;
	int index;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	/* A child added while the session is down is announced on the next
	 * connect, still offline. */
	mock_publish_count = 0;
	mqtt_app_mock_simulate_remote_disconnect();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&second));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);
	mqtt_app_mock_simulate_connect();

	index = find_publish(NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "online", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	index = find_publish(NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);

	index = find_publish(NODERED_CHILD_META_TOPIC(NODERED_SECOND_CHILD_ID),
			     0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_SECOND_CHILD_ID),
		"offline", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
}

/* A reconnect announces the gateway and every child from the transport poll
 * thread; the bounded command queue cannot drain until the callback returns.
 * The documents that did not fit stay pending, and the periodic retry timer of
 * the integration hands them over without any API call - verified here with
 * the health publication switched off, which would otherwise flush them
 * periodically too. */
static void
test_reconnect_announcements_survive_a_full_transport_queue(void)
{
	hq_integration_child_t first =
		make_child(NODERED_CHILD_ID, "Node A");
	hq_integration_child_t second =
		make_child(NODERED_SECOND_CHILD_ID, "Node B");
	mock_publish_record_t record;
	int index;
	uint32_t waited_ms = 0u;

	/* The health publication is the other deferred publisher; switching it
	 * off leaves the retry timer as the only one. */
	nodered_integration_set_health_period_s(0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&first));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&second));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_SECOND_CHILD_ID,
						true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_SECOND_CHILD_ID,
						   NODERED_STATE_DOCUMENT));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_state(NODERED_STATE_DOCUMENT));

	mqtt_app_mock_simulate_remote_disconnect();
	mock_publish_count = 0;

	/* The transport queue holds eight commands: gateway meta, availability
	 * and state plus two children of three documents need nine. */
	mqtt_app_mock_set_publish_budget(8);
	mqtt_app_mock_simulate_connect();
	TEST_ASSERT_EQUAL_INT(8, mock_publish_count);
	TEST_ASSERT_EQUAL_INT(
		-1,
		find_publish(
			NODERED_CHILD_STATE_TOPIC(NODERED_SECOND_CHILD_ID),
			0));

	/* The queue is still full and the status is a snapshot: polling it
	 * cannot hand the rest over either. */
	(void)status_snapshot();
	TEST_ASSERT_EQUAL_INT(8, mqtt_app_mock_publish_count());

	/* Once the queue has drained, the retry timer publishes the pending
	 * child state document - with no API call at all. */
	mqtt_app_mock_set_publish_budget(-1);
	while (find_publish(
			NODERED_CHILD_STATE_TOPIC(NODERED_SECOND_CHILD_ID),
			0) < 0 &&
	       waited_ms < NODERED_RETRY_WAIT_MS) {
		(void)osal_task_delay_ms(25u);
		waited_ms += 25u;
	}

	/* Every document of the reconnect arrived: the gateway meta,
	 * availability and state, and the meta, availability and state of both
	 * children. */
	index = find_publish(NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the first child meta was re-announced");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish_payload(
			   NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			   "online", 0));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish(NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID),
				0));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish(
			   NODERED_CHILD_META_TOPIC(NODERED_SECOND_CHILD_ID),
			   0));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish_payload(
			   NODERED_CHILD_AVAILABILITY_TOPIC(
				   NODERED_SECOND_CHILD_ID),
			   "online", 0));
	index = find_publish(
		NODERED_CHILD_STATE_TOPIC(NODERED_SECOND_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the pending child state was published");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_EQUAL_INT(9, mqtt_app_mock_publish_count());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status_snapshot().connection);
}

static void test_removal_while_disconnected_is_finished_on_reconnect(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	mock_publish_record_t record;
	int index;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	mqtt_app_mock_simulate_remote_disconnect();
	mock_publish_count = 0;

	/* Nothing can be published while the session is down, but the removal
	 * is kept as a tombstone for the next connect. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_NOT_CONNECTED,
		hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(0, mock_publish_count);

	/* The child is logically removed already. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));

	mqtt_app_mock_simulate_connect();

	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "offline",
		0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the removed child was reported offline");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);

	index = find_publish_payload(
		NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index,
					     "the child meta was cleared");
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the child availability was cleared");
	index = find_publish_payload(
		NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index,
					     "the child state was cleared");

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
}

/* Only two of the four cleanup publications fit the bounded transport queue:
 * `offline` and the meta clear are accepted, the availability and state clears
 * fail. The ordered cleanup stops there, so the retry starts over from the
 * availability clear and never repeats `offline`. */
static void test_removal_cleanup_retries_a_partial_publish_failure(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	mock_publish_record_t record;
	int index;
	uint32_t waited_ms = 0u;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	mock_publish_count = 0;
	mqtt_app_mock_set_publish_budget(2);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(2, mock_publish_count);

	/* The tombstone still holds the remaining clears: the child is gone and
	 * its slot cannot be reused yet. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));

	/* The deferred retry timer finishes the cleanup with no API call. */
	mqtt_app_mock_set_publish_budget(-1);
	while (mqtt_app_mock_publish_count() < 4 &&
	       waited_ms < NODERED_RETRY_WAIT_MS) {
		(void)osal_task_delay_ms(25u);
		waited_ms += 25u;
	}
	TEST_ASSERT_EQUAL_INT(4, mqtt_app_mock_publish_count());

	/* The two remaining clears were published; offline was not repeated. */
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the child availability was cleared");
	index = find_publish_payload(
		NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, index,
					     "the child state was cleared");
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "offline",
		0);
	TEST_ASSERT_GREATER_OR_EQUAL_INT_MESSAGE(0, index,
						 "offline was published");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_EQUAL_INT(
		-1,
		find_publish_payload(
			NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			"offline", index + 1));

	/* The cleanup completed, so the slot can be used again. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
}

/* The offline publication is the prerequisite of the ordered removal cleanup:
 * when the transport refuses it, no retained topic is cleared - nothing is
 * published at all - so the retry starts over with `offline` and the final
 * publication of the availability topic is the empty clear, not the offline
 * marker. */
static void
test_removal_cleanup_retries_a_refused_offline_publication(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	mock_publish_record_t record;
	int index;
	uint32_t waited_ms = 0u;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	mock_publish_count = 0;
	/* The transport refuses every publication: the offline marker cannot be
	 * queued, so no clear may be attempted and every flag stays pending. */
	mqtt_app_mock_set_publish_budget(0);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(0, mqtt_app_mock_publish_count());

	/* The tombstone holds the whole cleanup: the child is gone and its
	 * slot cannot be reused yet. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));

	/* The deferred retry timer completes the ordered cleanup with no API
	 * call: offline first, then the empty retained clears. */
	mqtt_app_mock_set_publish_budget(-1);
	while (mqtt_app_mock_publish_count() < 4 &&
	       waited_ms < NODERED_RETRY_WAIT_MS) {
		(void)osal_task_delay_ms(25u);
		waited_ms += 25u;
	}
	TEST_ASSERT_EQUAL_INT(4, mqtt_app_mock_publish_count());

	/* The offline marker was published, and no clear came before it: it is
	 * the first publication of the availability topic in this window. */
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "offline",
		0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the removed child was reported offline");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_EQUAL_INT(
		index,
		find_publish(NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			     0));

	/* The final publication of the availability topic is the empty clear:
	 * the clear of the retained availability came after the offline marker
	 * that explains it, and nothing was published after the clear. */
	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, index, "the child availability was cleared");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish_payload(NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID),
					"", 0));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish_payload(NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID),
					"", 0));
	TEST_ASSERT_EQUAL_INT(
		-1,
		find_publish(NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			     index + 1));

	/* The cleanup completed, so the slot can be used again. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
}

/* A child event the bounded transport queue refuses is not lost: the child
 * keeps the document whole - with the `seq` and `event_id` it was numbered
 * with - and the pending pump hands it over once the queue accepts
 * publications again, with no API call at all. The sequence number is spent
 * only by the accepted publication, and the events keep their order. */
static void test_a_refused_child_event_is_retried_by_the_pending_pump(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	mock_publish_record_t record;
	cJSON *document;
	uint32_t waited_ms = 0u;
	int first;
	int second;

	/* The health publication is the other deferred publisher; switching it
	 * off leaves the retry timer as the one that hands the event over. */
	nodered_integration_set_health_period_s(0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	mock_publish_count = 0;

	/* The transport refuses every publication: neither event can be queued,
	 * and neither spends its sequence number. */
	mqtt_app_mock_set_publish_budget(0);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_TRANSPORT,
		hq_integration_publish_child_event(NODERED_CHILD_ID, "out1",
						   "activated",
						   "{\"level\":42}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_TRANSPORT,
		hq_integration_publish_child_event(NODERED_CHILD_ID, "out1",
						   "released", NULL));
	TEST_ASSERT_EQUAL_INT(0, mqtt_app_mock_publish_count());

	/* Once the queue drains, the retry timer publishes both - in the order
	 * they were numbered in - with no API call. */
	mqtt_app_mock_set_publish_budget(-1);
	while (count_publishes_on(NODERED_CHILD_EVENT_TOPIC(NODERED_CHILD_ID)) <
		       2 &&
	       waited_ms < NODERED_RETRY_WAIT_MS) {
		(void)osal_task_delay_ms(25u);
		waited_ms += 25u;
	}
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		2,
		count_publishes_on(NODERED_CHILD_EVENT_TOPIC(NODERED_CHILD_ID)),
		"the pending child events were never published");

	first = find_publish(NODERED_CHILD_EVENT_TOPIC(NODERED_CHILD_ID), 0);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, first,
					     "the refused event was lost");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(first, &record));
	TEST_ASSERT_EQUAL_INT(1, record.qos);
	TEST_ASSERT_FALSE(record.retain);
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "seq", 1);
	assert_string_member(document, "event_id", "b007c0de-1");
	assert_string_member(document, "entity", "out1");
	assert_string_member(document, "name", "activated");
	TEST_ASSERT_TRUE(cJSON_IsObject(
		cJSON_GetObjectItemCaseSensitive(document, "data")));
	cJSON_Delete(document);

	second = find_publish(NODERED_CHILD_EVENT_TOPIC(NODERED_CHILD_ID),
			      first + 1);
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0, second, "the second refused event was lost");
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(second, &record));
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "seq", 2);
	assert_string_member(document, "event_id", "b007c0de-2");
	assert_string_member(document, "name", "released");
	TEST_ASSERT_NULL(
		cJSON_GetObjectItemCaseSensitive(document, "data"));
	cJSON_Delete(document);

	/* The next event continues from the sequence the accepted ones took. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_event(NODERED_CHILD_ID, "out1",
						   "activated", NULL));
	second = find_publish(NODERED_CHILD_EVENT_TOPIC(NODERED_CHILD_ID),
			      second + 1);
	TEST_ASSERT_GREATER_OR_EQUAL(0, second);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(second, &record));
	document = cJSON_Parse(record.message);
	TEST_ASSERT_NOT_NULL(document);
	assert_number_member(document, "seq", 3);
	assert_string_member(document, "event_id", "b007c0de-3");
	cJSON_Delete(document);
}

static void test_child_command_topic_parsing_is_strict(void)
{
	static const char *const rejected[] = {
		"hq/v1/other/" NODERED_CHILD_ID "/cmd/out1.set",
		NODERED_CHILD_COMMAND_TOPIC("+" NODERED_CHILD_ID, "out1.set"),
		NODERED_CHILD_COMMAND_TOPIC("node_", "out1.set"),
		NODERED_CHILD_COMMAND_TOPIC(NODERED_CHILD_ID "0", "out1.set"),
		NODERED_CHILD_COMMAND_TOPIC("", "out1.set"),
		NODERED_CHILD_COMMAND_TOPIC(NODERED_CHILD_ID "/extra", "out1.set"),
		NODERED_CHILD_COMMAND_TOPIC(NODERED_CHILD_ID, ""),
		NODERED_CHILD_COMMAND_TOPIC(NODERED_CHILD_ID, "out1.set/"),
		NODERED_CHILD_COMMAND_TOPIC(NODERED_CHILD_ID, "out1.set/extra"),
		NODERED_CHILD_COMMAND_RESULT_TOPIC(NODERED_CHILD_ID, "out1.set"),
		"hq/v1/" NODERED_DEFAULT_SITE "/" NODERED_CHILD_ID "/CMD/out1.set",
		"hq/v2/" NODERED_DEFAULT_SITE "/" NODERED_CHILD_ID "/cmd/out1.set",
	};
	hq_integration_child_t first = make_child(NODERED_CHILD_ID, "Node A");
	const char *payload;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&first));
	memset(&s_child_command, 0, sizeof(s_child_command));
	s_child_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command,
						&s_child_command));

	base = mock_publish_count;
	payload = command_envelope("c1", "r1", "{}");
	for (size_t i = 0u; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
		mqtt_app_mock_deliver_message(rejected[i], payload,
					      strlen(payload));
		TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, s_child_command.calls,
					       rejected[i]);
		TEST_ASSERT_EQUAL_INT_MESSAGE(base, mock_publish_count,
					      rejected[i]);
	}

	deliver_child_command(NODERED_CHILD_ID, "out1.set", payload);
	TEST_ASSERT_EQUAL_UINT(1u, s_child_command.calls);
}

#define NODERED_CHILD_FILTER(id) \
	"hq/v1/" NODERED_DEFAULT_SITE "/" id "/cmd/+"

/* A broker ACL grants the prefixes of the gateway and its children only, so
 * there is one filter per child and none for the whole site. */
static void test_every_child_has_its_own_command_subscription(void)
{
	hq_integration_child_t first = make_child(NODERED_CHILD_ID, "Node A");
	hq_integration_child_t second =
		make_child(NODERED_SECOND_CHILD_ID, "Node B");

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&first));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&second));

	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_NONE,
			      mqtt_app_subscription_state(
				      "hq/v1/" NODERED_DEFAULT_SITE "/+/cmd/+"));
	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_ACTIVE,
			      mqtt_app_subscription_state(
				      NODERED_CHILD_FILTER(NODERED_CHILD_ID)));
	TEST_ASSERT_EQUAL_INT(
		MQTT_SUBSCRIPTION_ACTIVE,
		mqtt_app_subscription_state(
			NODERED_CHILD_FILTER(NODERED_SECOND_CHILD_ID)));

	mqtt_app_mock_simulate_connect();
	(void)hq_integration_remove_child(NODERED_CHILD_ID);
	TEST_ASSERT_EQUAL_INT(MQTT_SUBSCRIPTION_NONE,
			      mqtt_app_subscription_state(
				      NODERED_CHILD_FILTER(NODERED_CHILD_ID)));
	TEST_ASSERT_EQUAL_INT(
		MQTT_SUBSCRIPTION_ACTIVE,
		mqtt_app_subscription_state(
			NODERED_CHILD_FILTER(NODERED_SECOND_CHILD_ID)));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_child_command(NULL, NULL));
	TEST_ASSERT_EQUAL_INT(
		MQTT_SUBSCRIPTION_NONE,
		mqtt_app_subscription_state(
			NODERED_CHILD_FILTER(NODERED_SECOND_CHILD_ID)));
}

static void test_status_counts_the_refused_subscriptions(void)
{
	hq_integration_child_t first = make_child(NODERED_CHILD_ID, "Node A");
	hq_integration_status_t status;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&first));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_EQUAL_UINT32(0u, status.refused_subscriptions);

	mqtt_app_mock_set_refused_topic(NODERED_CHILD_FILTER(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_status(&status));
	TEST_ASSERT_EQUAL_UINT32(1u, status.refused_subscriptions);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_child_command(NULL, NULL));
}

static void test_child_commands_are_routed_by_device(void)
{
	hq_integration_child_t first =
		make_child(NODERED_CHILD_ID, "Node A");
	hq_integration_child_t second =
		make_child(NODERED_SECOND_CHILD_ID, "Node B");
	cJSON *document;
	const cJSON *member;
	int base;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&first));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_add_child(&second));

	memset(&s_command, 0, sizeof(s_command));
	s_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_command(record_command,
							&s_command));
	memset(&s_child_command, 0, sizeof(s_child_command));
	s_child_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_child_command.response = "{\"done\":true}";
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command,
						&s_child_command));

	/* One subscription per child, next to the gateway's own filter. */
	TEST_ASSERT_EQUAL_INT(3, mock_subscribe_count);
	for (int i = 0; i < 3; i++) {
		TEST_ASSERT_EQUAL_INT(1, mock_subscribes[i].qos);
	}

	base = mock_publish_count;
	deliver_child_command(NODERED_CHILD_ID, "out1.set",
			      command_envelope("c1", "r1", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(1, s_child_command.calls);
	TEST_ASSERT_EQUAL_STRING(NODERED_CHILD_ID,
				 s_child_command.device_id);
	TEST_ASSERT_EQUAL_STRING("out1.set", s_child_command.name);
	TEST_ASSERT_EQUAL_STRING("{\"on\":true}", s_child_command.payload);
	TEST_ASSERT_EQUAL_INT(0, s_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(
		NODERED_CHILD_COMMAND_RESULT_TOPIC(NODERED_CHILD_ID, "out1.set"),
		mock_publishes[base].topic);
	document = cJSON_Parse(mock_publishes[base].message);
	TEST_ASSERT_NOT_NULL(document);
	member = cJSON_GetObjectItemCaseSensitive(document, "corr_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	TEST_ASSERT_EQUAL_STRING("r1", member->valuestring);
	TEST_ASSERT_TRUE(cJSON_IsTrue(
		cJSON_GetObjectItemCaseSensitive(document, "ok")));
	cJSON_Delete(document);

	/* The same command_id addressed to another child is a command of that
	 * device: each child owns its idempotency window. */
	base = mock_publish_count;
	deliver_child_command(NODERED_SECOND_CHILD_ID, "out1.pulse",
			      command_envelope("c1", "r2", "{}"));
	TEST_ASSERT_EQUAL_INT(2, s_child_command.calls);
	TEST_ASSERT_EQUAL_STRING(NODERED_SECOND_CHILD_ID,
				 s_child_command.device_id);
	TEST_ASSERT_EQUAL_STRING("out1.pulse", s_child_command.name);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(
		NODERED_CHILD_COMMAND_RESULT_TOPIC(NODERED_SECOND_CHILD_ID,
						   "out1.pulse"),
		mock_publishes[base].topic);

	/* A redelivery of the first command is answered from the window and
	 * never reaches the handler again. */
	base = mock_publish_count;
	deliver_child_command(NODERED_CHILD_ID, "out1.set",
			      command_envelope("c1", "r3", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(2, s_child_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(
		NODERED_CHILD_COMMAND_RESULT_TOPIC(NODERED_CHILD_ID, "out1.set"),
		mock_publishes[base].topic);

	/* The gateway's own commands still reach the gateway handler, even
	 * though the child wildcard also matches the gateway topic. */
	base = mock_publish_count;
	deliver_command("out1.set", command_envelope("c1", "r4", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_command.calls);
	TEST_ASSERT_EQUAL_INT(2, s_child_command.calls);
	TEST_ASSERT_EQUAL_INT(base + 1, mock_publish_count);
	TEST_ASSERT_EQUAL_STRING(NODERED_COMMAND_RESULT_TOPIC("out1.set"),
				 mock_publishes[base].topic);

	/* A command for a device that is not a child of this gateway is
	 * ignored. */
	base = mock_publish_count;
	deliver_child_command("nobody", "out1.set",
			      command_envelope("c9", "r9", "{}"));
	TEST_ASSERT_EQUAL_INT(2, s_child_command.calls);
	TEST_ASSERT_EQUAL_INT(base, mock_publish_count);

	/* Unregistering drops the wildcard subscription. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_child_command(NULL, NULL));
	deliver_child_command(NODERED_CHILD_ID, "out1.set",
			      command_envelope("c10", "r10", "{}"));
	TEST_ASSERT_EQUAL_INT(2, s_child_command.calls);
}

static void test_removing_a_child_publishes_offline_and_clears_retained(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	mock_publish_record_t record;
	int index;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child(NODERED_CHILD_ID));

	/* `offline` first, then every retained topic of the child cleared with
	 * an empty retained payload. */
	index = find_publish(NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			     0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_EQUAL_STRING("offline", record.message);
	TEST_ASSERT_TRUE(record.retain);
	TEST_ASSERT_EQUAL_INT(1, record.qos);

	index = find_publish_payload(
		NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);

	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);

	index = find_publish_payload(
		NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID), "", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
		hq_integration_publish_child_state(NODERED_CHILD_ID, "{}"));
}

static void test_deinit_marks_children_offline(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	mock_publish_record_t record;
	int index;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	mock_publish_count = 0;
	hq_integration_deinit();

	index = find_publish_payload(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID), "offline", 0);
	TEST_ASSERT_GREATER_OR_EQUAL(0, index);
	TEST_ASSERT_TRUE(mqtt_app_mock_publish_at(index, &record));
	TEST_ASSERT_TRUE(record.retain);
}

static volatile bool s_child_call_done;
static volatile hq_integration_result_t s_child_call_result;

static void set_child_offline_from_task(void *arg)
{
	(void)arg;
	s_child_call_result =
		hq_integration_set_child_online(NODERED_CHILD_ID, false);
	s_child_call_done = true;
}

static void test_a_child_update_waits_for_the_flush_of_the_retry_timer(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	osal_task_id_t task;
	uint32_t waited_ms = 0u;

	/* The health publication is the other deferred publisher; switching it
	 * off leaves the retry timer as the only one. */
	nodered_integration_set_health_period_s(0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));

	/* A reconnect that cannot publish anything leaves every document
	 * pending; the retry timer owns the flush that follows. */
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_set_publish_budget(0);
	mqtt_app_mock_simulate_connect();
	mock_publish_count = 0;

	/* The park is armed before the queue accepts publications again, so the
	 * timer cannot flush everything first: it parks inside the child
	 * availability publication, between the `online` the transport accepted
	 * and the pending flag it clears afterwards. */
	mqtt_app_mock_arm_publish_park(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID));
	mqtt_app_mock_set_publish_budget(-1);
	for (waited_ms = 0; !mqtt_app_mock_publish_parked() &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_mock_publish_parked(),
				 "the retry timer never published");

	/* The availability update runs beside the parked pump: it must wait for
	 * the pump instead of updating the child under it - the update that
	 * returned beside the pump would leave the retained availability at
	 * `online` with no pending retry. */
	s_child_call_done = false;
	s_child_call_result = HQ_INTEGRATION_ERR_TRANSPORT;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&task, "child_offline",
				 set_child_offline_from_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	(void)osal_task_delay_ms(150u);
	TEST_ASSERT_FALSE_MESSAGE(
		s_child_call_done,
		"the availability update returned while the retry timer still "
		"owned the child");
	TEST_ASSERT_EQUAL_INT(
		-1,
		find_publish_payload(
			NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			"offline", 0));

	/* Once the pump is released the update runs and publishes its own
	 * `offline`, so the call reports success and the retained availability
	 * of the child ends `offline`. */
	mqtt_app_mock_release_publish_park();
	for (waited_ms = 0; !s_child_call_done && waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_child_call_done, "the update never finished");
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, s_child_call_result);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(task));

	TEST_ASSERT_GREATER_OR_EQUAL(
		0,
		find_publish_payload(
			NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			"offline", 0));
}

/* ------------------------------------------------------------------------- */
/* Child concurrency regressions                                             */
/* ------------------------------------------------------------------------- */

#define NODERED_REPLACEMENT_CHILD_ID "node_c"

typedef struct {
	volatile bool started;
	volatile bool done;
} child_task_state_t;

static child_task_state_t s_remove_add_task;
static child_task_state_t s_old_command_task;
static volatile hq_integration_result_t s_remove_add_remove_result;
static volatile hq_integration_result_t s_remove_add_add_result;

/* Park the command path between its child lookup and its handler invocation,
 * so the interleaving below is deterministic instead of scheduler-dependent. */
static volatile bool s_race_park_armed;
static volatile bool s_race_parked;
static volatile bool s_race_release;

static uint32_t command_park_uptime_ms(void)
{
	if (s_race_park_armed && !s_race_parked) {
		s_race_parked = true;
		while (!s_race_release) {
			(void)osal_task_delay_ms(5u);
		}
	}
	return s_uptime_ms;
}

static void remove_and_reuse_child_task(void *arg)
{
	hq_integration_child_t replacement;

	(void)arg;
	s_remove_add_task.started = true;
	s_remove_add_remove_result =
		hq_integration_remove_child(NODERED_CHILD_ID);
	replacement = make_child(NODERED_REPLACEMENT_CHILD_ID, "Node C");
	s_remove_add_add_result = hq_integration_add_child(&replacement);
	s_remove_add_task.done = true;
}

static void deliver_old_child_command_task(void *arg)
{
	(void)arg;
	s_old_command_task.started = true;
	deliver_child_command(
		NODERED_CHILD_ID, "out1.set",
		command_envelope("cmd-race", "corr-race", "{\"on\":true}"));
	s_old_command_task.done = true;
}

/* Command versus removal and slot reuse.
 *
 * The command path is one pump transaction: the child lookup, the snapshot of
 * the device id, the handler check and the handler invocation cannot be
 * overtaken by a removal (tombstone, ordered cleanup, slot reuse). The
 * interleaving below is pinned by handshakes, not by sleeps: the command parks
 * itself inside its transaction after the lookup, the removal and the
 * replacement in the freed slot start while the transaction owns the child
 * table, and the removal parks on the wire inside the publication of its own
 * `offline` marker, so the slot cannot be reused before the command was
 * dispatched either. */
static void test_command_survives_removal_and_slot_reuse(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	osal_task_id_t remove_task;
	osal_task_id_t command_task;
	uint32_t waited_ms;

	/* The health publication is the other deferred publisher; switching it
	 * off leaves the retry timer as the only one. */
	nodered_integration_set_health_period_s(0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	memset(&s_child_command, 0, sizeof(s_child_command));
	s_child_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_child_command.response = "{\"done\":true}";
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command,
						&s_child_command));

	/* The command-path park holds the command inside its transaction: after
	 * the child lookup and the snapshot of the device id, before the handler
	 * check and the handler invocation. */
	s_race_park_armed = true;
	s_race_parked = false;
	s_race_release = false;
	nodered_integration_set_uptime_source(command_park_uptime_ms);

	s_old_command_task.started = false;
	s_old_command_task.done = false;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&command_task, "child_cmd_race",
				 deliver_old_child_command_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));

	/* The handshake of the phase: the command reached the park, so it owns
	 * the child table and holds the id it looked up. The wait only guards
	 * against a command that never arrives. */
	for (waited_ms = 0; !s_race_parked && waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_race_parked,
				 "the command never parked after its lookup");
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		0, s_child_command.calls,
		"the command reached its handler before the removal started");

	/* The removal and the replacement in the freed slot start while the
	 * command transaction owns the child table. The park on the availability
	 * topic then holds the removal inside the publication of its `offline`
	 * marker: the slot is still the tombstone's when the phase below
	 * observes the command's dispatch. */
	mqtt_app_mock_arm_publish_park(
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID));
	s_remove_add_task.started = false;
	s_remove_add_task.done = false;
	s_remove_add_remove_result = HQ_INTEGRATION_ERR_TRANSPORT;
	s_remove_add_add_result = HQ_INTEGRATION_ERR_TRANSPORT;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&remove_task, "child_remove_add",
				 remove_and_reuse_child_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (waited_ms = 0; !s_remove_add_task.started &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_remove_add_task.started,
				 "the removal task never started");

	/* Release the command: it dispatches to the child it looked up, with
	 * that child's id, and the removal follows it - its lookup finds the
	 * child only after the transaction ended, so the two never overlap. */
	s_race_release = true;
	for (waited_ms = 0; !mqtt_app_mock_publish_parked() &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(
		mqtt_app_mock_publish_parked(),
		"the removal never published its offline marker");
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		1, s_child_command.calls,
		"the command transaction never reached its handler");
	TEST_ASSERT_EQUAL_STRING_MESSAGE(
		NODERED_CHILD_ID, s_child_command.device_id,
		"the command was dispatched with the id of the child it looked "
		"up, not with an empty or a reused one");
	TEST_ASSERT_GREATER_OR_EQUAL(
		0,
		find_publish(
			NODERED_CHILD_COMMAND_RESULT_TOPIC(NODERED_CHILD_ID,
							   "out1.set"),
			0));
	TEST_ASSERT_FALSE_MESSAGE(
		s_remove_add_task.done,
		"the replacement reused the slot while the cleanup was still on "
		"the wire");

	/* Release the cleanup: it completes and only then the replacement takes
	 * the freed slot. */
	mqtt_app_mock_release_publish_park();
	for (waited_ms = 0; !(s_remove_add_task.done &&
			       s_old_command_task.done) &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_remove_add_task.done,
				 "the removal/reuse never finished");
	TEST_ASSERT_TRUE_MESSAGE(s_old_command_task.done,
				 "the command never finished");
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, s_remove_add_remove_result);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, s_remove_add_add_result);

	/* A command for the id of the removed child is not dispatched at all:
	 * the child that reused the slot is another device. */
	memset(&s_child_command, 0, sizeof(s_child_command));
	s_child_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_child_command.response = "{\"done\":true}";
	deliver_child_command(NODERED_CHILD_ID, "out1.set",
			      command_envelope("cmd-old", "corr-old", "{}"));
	TEST_ASSERT_EQUAL_INT_MESSAGE(
		0, s_child_command.calls,
		"a command for the removed child reached the replacement");

	/* The replacement owns the reused slot and is addressed by its own id. */
	deliver_child_command(NODERED_REPLACEMENT_CHILD_ID, "out1.set",
			      command_envelope("cmd-new", "corr-new", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_child_command.calls);
	TEST_ASSERT_EQUAL_STRING(NODERED_REPLACEMENT_CHILD_ID,
				 s_child_command.device_id);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(remove_task));
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(command_task));
	s_race_park_armed = false;
	s_race_release = true;
	nodered_integration_set_uptime_source(NULL);
	use_uptime(1000u);
}

/* A child command delivered while a child publication is parked on the wire
 * waits for the pump: the flush that owns the child table finishes before the
 * command transaction looks a child up. The handshake is the command's own
 * park inside that transaction: when it is reached, the pending announcement
 * of the child is already out, and the command still carries the child's id. */
static void test_child_command_waits_for_a_parked_announcement_flush(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	osal_task_id_t command_task;
	uint32_t waited_ms;

	/* The health publication is the other deferred publisher; switching it
	 * off leaves the retry timer as the one that parks mid-flush. */
	nodered_integration_set_health_period_s(0u);
	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_set_child_online(NODERED_CHILD_ID, true));

	memset(&s_child_command, 0, sizeof(s_child_command));
	s_child_command.result = HQ_INTEGRATION_COMMAND_ACCEPTED;
	s_child_command.response = "{\"done\":true}";
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(record_child_command,
						&s_child_command));

	/* Leave the child announcements pending, then park the flush of the
	 * retry timer inside the child meta publication: the pump lock is held
	 * while that publication is on the wire. */
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_set_publish_budget(0);
	mqtt_app_mock_simulate_connect();
	mock_publish_count = 0;
	mqtt_app_mock_arm_publish_park(
		NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID));
	mqtt_app_mock_set_publish_budget(-1);
	for (waited_ms = 0; !mqtt_app_mock_publish_parked() &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(mqtt_app_mock_publish_parked(),
				 "the retry timer never parked mid-flush");

	/* The command is delivered while the flush owns the child table, and it
	 * parks inside its own transaction once the table is free. */
	s_race_park_armed = true;
	s_race_parked = false;
	s_race_release = false;
	nodered_integration_set_uptime_source(command_park_uptime_ms);

	s_old_command_task.started = false;
	s_old_command_task.done = false;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&command_task, "child_cmd_flush",
				 deliver_old_child_command_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (waited_ms = 0; !s_old_command_task.started &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_old_command_task.started,
				 "the command task never started");

	mqtt_app_mock_release_publish_park();
	for (waited_ms = 0; !s_race_parked && waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(
		s_race_parked,
		"the command never reached its transaction after the flush");

	/* The parked command looked its child up after the flush finished: the
	 * pending announcement of the child was on the wire before that, and
	 * nothing reached the handler while the command holds the table. */
	TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
		0,
		find_publish_payload(
			NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
			"online", 0),
		"the command looked a child up before the pending flush ended");
	TEST_ASSERT_EQUAL_INT(0, s_child_command.calls);

	s_race_release = true;
	for (waited_ms = 0; !s_old_command_task.done &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_old_command_task.done,
				 "the command never finished");
	TEST_ASSERT_EQUAL_INT(1, s_child_command.calls);
	TEST_ASSERT_EQUAL_STRING(NODERED_CHILD_ID, s_child_command.device_id);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(command_task));
	s_race_park_armed = false;
	s_race_release = true;
	nodered_integration_set_uptime_source(NULL);
	use_uptime(1000u);
}

static volatile bool s_block_child_entered;
static volatile bool s_block_child_release;
static volatile unsigned s_block_child_calls;
static char s_block_child_device[HQ_INTEGRATION_ENTITY_ID_MAX_LEN + 1u];
static child_task_state_t s_unreg_command_task;
static child_task_state_t s_unregister_task;
static volatile hq_integration_result_t s_unregister_result;

static hq_integration_command_result_t
blocking_child_command(const char *device_id,
		       const hq_integration_command_t *command,
		       char *response_json, size_t response_size,
		       void *user_data)
{
	(void)command;
	(void)user_data;

	s_block_child_calls++;
	(void)snprintf(s_block_child_device, sizeof(s_block_child_device), "%s",
		       device_id);
	s_block_child_entered = true;
	while (!s_block_child_release) {
		(void)osal_task_delay_ms(5u);
	}
	(void)snprintf(response_json, response_size, "{\"done\":true}");
	return HQ_INTEGRATION_COMMAND_ACCEPTED;
}

static void deliver_blocked_child_command_task(void *arg)
{
	(void)arg;
	s_unreg_command_task.started = true;
	deliver_child_command(
		NODERED_CHILD_ID, "out1.set",
		command_envelope("cmd-unreg", "corr-unreg", "{}"));
	s_unreg_command_task.done = true;
}

static void unregister_child_handler_task(void *arg)
{
	(void)arg;
	s_unregister_task.started = true;
	s_unregister_result = hq_integration_on_child_command(NULL, NULL);
	s_unregister_task.done = true;
}

/* Command versus unregistration: the command handler is unregistered while a
 * child command is in the handler. The unregistration waits for the dispatch
 * to finish, the in-flight command ends with its result, and no further
 * command calls the cleared handler. */
static void test_unregistering_the_child_handler_waits_for_dispatch(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	osal_task_id_t command_task;
	osal_task_id_t unregister_task;
	uint32_t waited_ms;

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));

	s_block_child_entered = false;
	s_block_child_release = false;
	s_block_child_calls = 0;
	memset(s_block_child_device, 0, sizeof(s_block_child_device));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(blocking_child_command, NULL));
	mock_publish_count = 0;

	s_unreg_command_task.started = false;
	s_unreg_command_task.done = false;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&command_task, "child_cmd_unreg",
				 deliver_blocked_child_command_task, NULL,
				 NULL, OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (waited_ms = 0; !s_block_child_entered &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_block_child_entered,
				 "the child command never reached the handler");

	s_unregister_task.started = false;
	s_unregister_task.done = false;
	s_unregister_result = HQ_INTEGRATION_ERR_TRANSPORT;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&unregister_task, "child_unregister",
				 unregister_child_handler_task, NULL, NULL,
				 OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (waited_ms = 0; !s_unregister_task.started &&
			     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	(void)osal_task_delay_ms(150u);
	TEST_ASSERT_FALSE_MESSAGE(
		s_unregister_task.done,
		"the child handler was unregistered while a command was in "
		"flight");

	s_block_child_release = true;
	for (waited_ms = 0;
	     !(s_unregister_task.done && s_unreg_command_task.done) &&
	     waited_ms < NODERED_RETRY_WAIT_MS;
	     waited_ms += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE_MESSAGE(s_unregister_task.done,
				 "the unregistration never finished");
	TEST_ASSERT_TRUE_MESSAGE(s_unreg_command_task.done,
				 "the in-flight command never finished");
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, s_unregister_result);
	TEST_ASSERT_EQUAL_INT(1, s_block_child_calls);
	TEST_ASSERT_EQUAL_STRING(NODERED_CHILD_ID, s_block_child_device);

	/* The in-flight command ended consistently: its result was published. */
	TEST_ASSERT_GREATER_OR_EQUAL(
		0,
		find_publish(
			NODERED_CHILD_COMMAND_RESULT_TOPIC(NODERED_CHILD_ID,
							   "out1.set"),
			0));

	/* No command reaches the cleared handler after the unregistration. */
	deliver_child_command(NODERED_CHILD_ID, "out1.set",
			      command_envelope("cmd-after-unreg",
					       "corr-after-unreg", "{}"));
	TEST_ASSERT_EQUAL_INT(1, s_block_child_calls);

	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(command_task));
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(unregister_task));
}

/* ------------------------------------------------------------------------- */
/* boot id, listener removal and event numbering across threads              */
/* ------------------------------------------------------------------------- */

/** The `event_id` of the publication of one event of a new session. */
static void first_event_id(char *out, size_t capacity)
{
	cJSON *document;
	const cJSON *member;

	use_uptime(1000u);
	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_publish_event("out1", "activated",
							   NULL));
	document = published_document(NODERED_EVENT_TOPIC);
	member = cJSON_GetObjectItemCaseSensitive(document, "event_id");
	TEST_ASSERT_TRUE(cJSON_IsString(member));
	(void)snprintf(out, capacity, "%s", member->valuestring);
	cJSON_Delete(document);
	hq_integration_deinit();
}

static void test_boot_id_of_the_platform_differs_between_equal_uptimes(void)
{
	char first[40];
	char second[40];

	nodered_integration_set_random_source(NULL);
	first_event_id(first, sizeof(first));
	first_event_id(second, sizeof(second));
	TEST_ASSERT_TRUE(strcmp(first, second) != 0);
}

#define HEARTBEAT_PAYLOAD "{\"v\":1,\"ts\":1766000000000,\"seq\":1}"

static void deliver_one_room_heartbeat(void)
{
	mqtt_app_mock_deliver_message(NODERED_HEARTBEAT_TOPIC,
				      HEARTBEAT_PAYLOAD,
				      sizeof(HEARTBEAT_PAYLOAD) - 1u);
}

static void *deliver_one_heartbeat(void *arg)
{
	(void)arg;
	deliver_one_room_heartbeat();
	return NULL;
}

typedef struct parked_listener {
	atomic_bool entered;
	atomic_bool release;
	atomic_bool removed;
} parked_listener_t;

static void park_in_heartbeat(uint64_t ts_ms, uint32_t seq, void *user_data)
{
	parked_listener_t *listener = user_data;

	(void)ts_ms;
	(void)seq;
	atomic_store(&listener->entered, true);
	while (!atomic_load(&listener->release)) {
		(void)osal_task_delay_ms(1u);
	}
}

static void *remove_parked_listener(void *arg)
{
	parked_listener_t *listener = arg;

	(void)hq_integration_off_controller_heartbeat(park_in_heartbeat,
						      listener);
	atomic_store(&listener->removed, true);
	return NULL;
}

static void init_with_a_room(void)
{
	hq_integration_config_t config = k_config;

	config.room_id = NODERED_ROOM_ID;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));
}

static void test_removing_a_listener_waits_for_its_running_call(void)
{
	parked_listener_t listener;
	pthread_t dispatcher;
	pthread_t remover;

	atomic_init(&listener.entered, false);
	atomic_init(&listener.release, false);
	atomic_init(&listener.removed, false);
	init_with_a_room();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_controller_heartbeat(
				      park_in_heartbeat, &listener));

	TEST_ASSERT_EQUAL_INT(0, pthread_create(&dispatcher, NULL,
						deliver_one_heartbeat, NULL));
	while (!atomic_load(&listener.entered)) {
		(void)osal_task_delay_ms(1u);
	}
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&remover, NULL,
						remove_parked_listener,
						&listener));
	(void)osal_task_delay_ms(50u);
	const bool removed_while_running = atomic_load(&listener.removed);

	atomic_store(&listener.release, true);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(dispatcher, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(remover, NULL));
	TEST_ASSERT_FALSE(removed_while_running);
}

static void remove_itself(uint64_t ts_ms, uint32_t seq, void *user_data)
{
	int *calls = user_data;

	(void)ts_ms;
	(void)seq;
	(*calls)++;
	(void)hq_integration_off_controller_heartbeat(remove_itself, user_data);
}

static void test_a_listener_may_remove_itself(void)
{
	int calls = 0;

	init_with_a_room();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_on_controller_heartbeat(
				      remove_itself, &calls));
	deliver_one_room_heartbeat();
	deliver_one_room_heartbeat();
	TEST_ASSERT_EQUAL_INT(1, calls);
}

#define LISTENER_ROUNDS 100

typedef struct churn_listener {
	/** False once the removal returned: the context counts as released. */
	atomic_bool alive;
	atomic_int calls;
	atomic_int late_calls;
} churn_listener_t;

static atomic_bool s_churn_stop;

static void observe_churn(uint64_t ts_ms, uint32_t seq, void *user_data)
{
	churn_listener_t *listener = user_data;

	(void)ts_ms;
	(void)seq;
	atomic_fetch_add(&listener->calls, 1);
	(void)sched_yield();
	if (!atomic_load(&listener->alive)) {
		atomic_fetch_add(&listener->late_calls, 1);
	}
}

static void *deliver_heartbeats_until_stopped(void *arg)
{
	(void)arg;
	while (!atomic_load(&s_churn_stop)) {
		deliver_one_room_heartbeat();
		(void)sched_yield();
	}
	return NULL;
}

static void test_listeners_come_and_go_while_heartbeats_arrive(void)
{
	static churn_listener_t listeners[LISTENER_ROUNDS];
	pthread_t dispatcher;
	int late_calls = 0;
	int failures = 0;

	init_with_a_room();
	atomic_store(&s_churn_stop, false);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&dispatcher, NULL,
						deliver_heartbeats_until_stopped,
						NULL));
	for (int round = 0; round < LISTENER_ROUNDS; round++) {
		churn_listener_t *listener = &listeners[round];

		atomic_store(&listener->alive, true);
		atomic_store(&listener->calls, 0);
		atomic_store(&listener->late_calls, 0);
		if (hq_integration_on_controller_heartbeat(
			    observe_churn, listener) != HQ_INTEGRATION_OK) {
			failures++;
			break;
		}
		while (atomic_load(&listener->calls) == 0) {
			(void)sched_yield();
		}
		if (hq_integration_off_controller_heartbeat(
			    observe_churn, listener) != HQ_INTEGRATION_OK) {
			failures++;
		}
		atomic_store(&listener->alive, false);
	}
	atomic_store(&s_churn_stop, true);
	TEST_ASSERT_EQUAL_INT(0, pthread_join(dispatcher, NULL));
	for (int round = 0; round < LISTENER_ROUNDS; round++) {
		late_calls += atomic_load(&listeners[round].late_calls);
	}
	TEST_ASSERT_EQUAL_INT(0, failures);
	TEST_ASSERT_EQUAL_INT(0, late_calls);
}

static void *publish_one_event(void *arg)
{
	(void)arg;
	(void)hq_integration_publish_event("out1", "activated", NULL);
	return NULL;
}

/** `seq` of the publication at @p index, 0 when there is none. */
static uint32_t published_seq(int index)
{
	mock_publish_record_t record;
	cJSON *document;
	const cJSON *member;
	uint32_t seq = 0u;

	if (!mqtt_app_mock_publish_at(index, &record)) {
		return 0u;
	}
	document = cJSON_Parse(record.message);
	member = cJSON_GetObjectItemCaseSensitive(document, "seq");
	if (cJSON_IsNumber(member)) {
		seq = (uint32_t)member->valuedouble;
	}
	cJSON_Delete(document);
	return seq;
}

static void test_an_event_in_flight_keeps_its_sequence_number_to_itself(void)
{
	pthread_t first;
	pthread_t second;

	TEST_ASSERT_TRUE(init_integration());
	mock_publish_count = 0;
	mqtt_app_mock_arm_publish_park(NODERED_EVENT_TOPIC);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&first, NULL, publish_one_event,
						NULL));
	while (!mqtt_app_mock_publish_parked()) {
		(void)osal_task_delay_ms(1u);
	}
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&second, NULL,
						publish_one_event, NULL));
	(void)osal_task_delay_ms(50u);
	mqtt_app_mock_release_publish_park();
	TEST_ASSERT_EQUAL_INT(0, pthread_join(first, NULL));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(second, NULL));

	TEST_ASSERT_EQUAL_INT(2, mqtt_app_mock_publish_count());
	TEST_ASSERT_EQUAL_UINT32(1u, published_seq(0));
	TEST_ASSERT_EQUAL_UINT32(2u, published_seq(1));
}

/* Events of one thread per round: two threads stay within the publication log
 * of the mock. */
#define EVENTS_PER_THREAD 16

static void *publish_many_events(void *arg)
{
	for (int i = 0; i < EVENTS_PER_THREAD; i++) {
		(void)publish_one_event(arg);
	}
	return NULL;
}

static void test_two_publishing_threads_never_share_a_sequence_number(void)
{
	bool seen[2 * EVENTS_PER_THREAD + 1];
	pthread_t first;
	pthread_t second;

	TEST_ASSERT_TRUE(init_integration());
	for (int round = 0; round < 100; round++) {
		mock_publish_count = 0;
		nodered_integration_set_event_seq(0u);
		memset(seen, 0, sizeof(seen));
		TEST_ASSERT_EQUAL_INT(0, pthread_create(&first, NULL,
							publish_many_events,
							NULL));
		TEST_ASSERT_EQUAL_INT(0, pthread_create(&second, NULL,
							publish_many_events,
							NULL));
		TEST_ASSERT_EQUAL_INT(0, pthread_join(first, NULL));
		TEST_ASSERT_EQUAL_INT(0, pthread_join(second, NULL));
		TEST_ASSERT_EQUAL_INT(2 * EVENTS_PER_THREAD,
				      mqtt_app_mock_publish_count());
		for (int i = 0; i < 2 * EVENTS_PER_THREAD; i++) {
			const uint32_t seq = published_seq(i);

			TEST_ASSERT_TRUE(seq >= 1u &&
					 seq <= 2u * EVENTS_PER_THREAD);
			TEST_ASSERT_FALSE(seen[seq]);
			seen[seq] = true;
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Fixture and runner                                                        */
/* ------------------------------------------------------------------------- */

/* ------------------------------------------------------------------------- */
/* Removal on a dying link, and the timers beside a running command handler   */
/* ------------------------------------------------------------------------- */

/* `mqtt_app_publish()` accepted the whole cleanup, but the session dropped
 * before the transport thread sent it: the broker still holds the retained
 * topics, so the cleanup has to be sent again on the next connect. */
static void test_removal_on_a_dying_link_is_sent_again_on_the_next_connect(void)
{
	static const char *const cleared[] = {
		NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID),
		NODERED_CHILD_AVAILABILITY_TOPIC(NODERED_CHILD_ID),
		NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID),
	};
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_publish_child_state(NODERED_CHILD_ID,
						   NODERED_STATE_DOCUMENT));

	mqtt_app_mock_set_link_dropping(true);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_set_link_dropping(false);
	mock_publish_count = 0;
	mqtt_app_mock_simulate_connect();
	(void)osal_task_delay_ms(100u);

	for (size_t index = 0; index < 3u; index++) {
		TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(
			0, find_publish_payload(cleared[index], "", 0),
			cleared[index]);
	}
	/* Delivered now: nothing is left of the child. */
	mock_publish_count = 0;
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();
	(void)osal_task_delay_ms(60u);
	TEST_ASSERT_EQUAL_INT(-1, find_publish(cleared[0], 0));
}

/* The slot waits for the PUBACKs; the same child may come back before them,
 * and then nothing of the removed one may stay retained. */
static void test_a_child_comes_back_before_its_removal_is_acknowledged(void)
{
	const char *state_topic = NODERED_CHILD_STATE_TOPIC(NODERED_CHILD_ID);
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");

	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	mqtt_app_mock_set_hold_pubacks(true);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_remove_child(NODERED_CHILD_ID));
	mqtt_app_mock_set_hold_pubacks(false);

	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	TEST_ASSERT_GREATER_OR_EQUAL(
		0, find_publish(NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID), 0));
	TEST_ASSERT_GREATER_OR_EQUAL(0,
				     find_publish_payload(state_topic, "", 0));

	/* The clears of the old child are forgotten with its tombstone. */
	mock_publish_count = 0;
	mqtt_app_mock_simulate_remote_disconnect();
	mqtt_app_mock_simulate_connect();
	(void)osal_task_delay_ms(60u);
	TEST_ASSERT_EQUAL_INT(
		-1, find_publish_payload(
			    NODERED_CHILD_META_TOPIC(NODERED_CHILD_ID), "", 0));
}

/* The timers share one daemon on the target, so a callback that waits for the
 * pump while a command handler runs stalls every software timer. */
static void test_timer_callbacks_do_not_wait_for_a_command_handler(void)
{
	hq_integration_child_t child = make_child(NODERED_CHILD_ID, "Node A");
	osal_task_id_t command_task;
	unsigned ticks;

	nodered_integration_set_health_period_s(1u);
	TEST_ASSERT_TRUE(init_integration());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_add_child(&child));
	s_block_child_release = false;
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_OK,
		hq_integration_on_child_command(blocking_child_command, NULL));
	mock_publish_count = 0;
	TEST_ASSERT_EQUAL_INT(
		OSAL_SUCCESS,
		osal_task_create(&command_task, "child_cmd_timer",
				 deliver_blocked_child_command_task, NULL,
				 NULL, OSAL_TASK_MIN_STACK_SIZE, 10u, NULL));
	for (unsigned waited = 0u;
	     !s_block_child_entered && waited < NODERED_RETRY_WAIT_MS;
	     waited += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE(s_block_child_entered);

	ticks = atomic_load(&s_retry_probe.left);
	(void)osal_task_delay_ms(1300u);
	ticks = atomic_load(&s_retry_probe.left) - ticks;
	const unsigned health_ticks = atomic_load(&s_health_probe.left);
	const int health = find_publish(NODERED_HEALTH_TOPIC, 0);

	/* Released before the assertions: a failure must not leave the handler
	 * holding the pump for the teardown. */
	s_block_child_release = true;
	for (unsigned waited = 0u;
	     !s_unreg_command_task.done && waited < NODERED_RETRY_WAIT_MS;
	     waited += 10u) {
		(void)osal_task_delay_ms(10u);
	}
	TEST_ASSERT_TRUE(s_unreg_command_task.done);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_task_delete(command_task));

	TEST_ASSERT_GREATER_THAN_UINT_MESSAGE(5u, ticks,
					      "the retry timer is blocked");
	TEST_ASSERT_GREATER_THAN_UINT_MESSAGE(0u, health_ticks,
					      "the health timer is blocked");
	TEST_ASSERT_GREATER_OR_EQUAL(0, health);
}

void setUp(void)
{
	mqtt_app_mock_reset();
	memset(&s_command, 0, sizeof(s_command));
	s_uptime_ms = 0u;
	nodered_integration_set_uptime_source(NULL);
	nodered_integration_set_random_source(fixed_random);
	/* The period of the profile: a case that shortens it restores it here. */
	nodered_integration_set_health_period_s(
		CONFIG_HQ_NODERED_HEALTH_PERIOD_S);
	/* The platform capability: the host build reports no heap. */
	nodered_integration_set_free_heap_source(NULL);
	s_heap_available = false;
	s_heap_bytes = 0u;
	s_heap_park_armed = false;
	s_heap_parked = false;
	s_heap_release = false;
	s_timer_start_calls = 0;
	s_timer_start_fault = false;
	s_timer_delete_calls = 0;
	s_timer_delete_failures_left = 0;
	s_timer_delete_fault = false;
	s_child_call_done = false;
	s_child_call_result = HQ_INTEGRATION_OK;
	s_callback_deinit_armed = false;
	s_callback_deinit_called = false;
	s_race_park_armed = false;
	s_race_parked = false;
	s_race_release = true;
	s_remove_add_task.started = false;
	s_remove_add_task.done = false;
	s_old_command_task.started = false;
	s_old_command_task.done = false;
	s_remove_add_remove_result = HQ_INTEGRATION_OK;
	s_remove_add_add_result = HQ_INTEGRATION_OK;
	s_block_child_entered = false;
	s_block_child_release = true;
	s_block_child_calls = 0;
	memset(s_block_child_device, 0, sizeof(s_block_child_device));
	s_unreg_command_task.started = false;
	s_unreg_command_task.done = false;
	s_unregister_task.started = false;
	s_unregister_task.done = false;
	s_unregister_result = HQ_INTEGRATION_OK;
	nodered_integration_set_health_timer_start_source(NULL);
	nodered_integration_set_health_timer_delete_source(NULL);
}

void tearDown(void)
{
	hq_integration_deinit();
}

/* ------------------------------------------------------------------------- */
/* The documents of the contract, taken off the wire                         */
/* ------------------------------------------------------------------------- */

/*
 * The cases above compare the published documents with the member sets of the
 * payload schemas of contracts/mqtt.asyncapi.yaml; the schema gate
 * (tests/tools/test_codegen.py) validates the schemas themselves with
 * jsonschema. This mode closes the two: it publishes the event documents the
 * bridge emits (with and without `data`) through the same implementation the
 * cases drive, writes each one - exactly the bytes the transport was given -
 * into the directory named on the command line, and exits. The Python suite
 * validates those files against the schema.
 *
 *     hq_nodered_tests --dump-payloads <directory>
 */

#define NODERED_PAYLOAD_PATH_MAX_LEN 512u

/** Write the message of the publication at @p index to <dir>/<name>.json. */
static bool write_publication(const char *directory, const char *name,
			      int index)
{
	mock_publish_record_t record;
	char path[NODERED_PAYLOAD_PATH_MAX_LEN];
	FILE *file;
	int written;

	if (!mqtt_app_mock_publish_at(index, &record)) {
		fprintf(stderr, "no publication at %d (%s)\n", index, name);
		return false;
	}

	written = snprintf(path, sizeof(path), "%s/%s.json", directory, name);
	if (written <= 0 || (size_t)written >= sizeof(path)) {
		fprintf(stderr, "path of '%s' does not fit\n", name);
		return false;
	}

	file = fopen(path, "w");
	if (file == NULL) {
		fprintf(stderr, "cannot write '%s'\n", path);
		return false;
	}
	(void)fputs(record.message, file);
	(void)fputs("\n", file);
	(void)fclose(file);

	return true;
}

/** Publish the documents of the contract and write them into @p directory. */
static int dump_payloads(const char *directory)
{
	bool ok = true;
	int index;

	/* An event with a `data` object. */
	setUp();
	use_uptime(1000u);
	if (!init_integration()) {
		fprintf(stderr, "init failed\n");
		return 1;
	}
	use_uptime(1234u);
	ok = hq_integration_publish_event("reader", "tag_detected",
					  "{\"uid\":\"04a1b2c3\"}") ==
		     HQ_INTEGRATION_OK &&
	     ok;
	index = find_publish(NODERED_EVENT_TOPIC, 0);
	ok = index >= 0 &&
		     write_publication(directory, "event_with_data", index) &&
	     ok;
	tearDown();

	/* An event without `data`: the member is optional in the schema. */
	setUp();
	use_uptime(1000u);
	if (!init_integration()) {
		fprintf(stderr, "init failed\n");
		return 1;
	}
	use_uptime(1234u);
	ok = hq_integration_publish_event("out1", "activated", NULL) ==
		     HQ_INTEGRATION_OK &&
	     ok;
	index = find_publish(NODERED_EVENT_TOPIC, 0);
	ok = index >= 0 &&
		     write_publication(directory, "event_without_data", index) &&
	     ok;
	tearDown();

	/* A health document with the free heap of a platform that reports one. */
	setUp();
	nodered_integration_set_health_period_s(0u);
	use_free_heap(true, 184320u);
	use_uptime(1000u);
	if (!init_integration()) {
		fprintf(stderr, "init failed\n");
		return 1;
	}
	use_uptime(95000u);
	ok = nodered_integration_publish_health() == HQ_INTEGRATION_OK && ok;
	index = find_publish(NODERED_HEALTH_TOPIC, 0);
	ok = index >= 0 &&
		     write_publication(directory, "health_with_heap", index) &&
	     ok;
	tearDown();

	/* A health document without a free heap: the member is optional. */
	setUp();
	nodered_integration_set_health_period_s(0u);
	use_free_heap(false, 0u);
	use_uptime(1234u);
	if (!init_integration()) {
		fprintf(stderr, "init failed\n");
		return 1;
	}
	ok = nodered_integration_publish_health() == HQ_INTEGRATION_OK && ok;
	index = find_publish(NODERED_HEALTH_TOPIC, 0);
	ok = index >= 0 &&
		     write_publication(directory, "health_without_heap",
				       index) &&
	     ok;
	tearDown();

	return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "--dump-payloads") == 0) {
		return dump_payloads(argv[2]);
	}

	UNITY_BEGIN();
	RUN_TEST(test_init_rejects_an_incomplete_configuration);
	RUN_TEST(test_init_rejects_an_unsupported_endpoint);
	RUN_TEST(test_tls_material_on_a_plaintext_endpoint_is_rejected);
	RUN_TEST(test_init_rejects_an_unusable_topic_id);
	RUN_TEST(test_init_rejects_malformed_meta_entities);
	RUN_TEST(test_init_registers_the_availability_will);
	RUN_TEST(test_init_rejects_an_unrepresentable_transport_string);
	RUN_TEST(test_init_keeps_a_maximum_length_transport_string);
	RUN_TEST(test_blank_credential_selects_an_unauthenticated_session);
	RUN_TEST(test_init_fails_when_the_availability_will_is_rejected);
	RUN_TEST(test_connect_publishes_meta_then_availability);
	RUN_TEST(test_meta_payload_describes_the_device_contract);
	RUN_TEST(test_a_device_without_a_contract_description_still_has_a_meta);
	RUN_TEST(test_site_id_namespaces_the_topics);
	RUN_TEST(test_status_is_offline_before_init);
	RUN_TEST(test_status_is_ready_once_the_meta_document_is_published);
	RUN_TEST(test_a_failed_connect_is_not_ready);
	RUN_TEST(test_publish_state_wraps_the_document_in_the_envelope);
	RUN_TEST(test_publish_state_lifts_failsafe_and_params);
	RUN_TEST(test_publish_state_lifts_gateway_node_members);
	RUN_TEST(test_publish_state_rejects_an_invalid_document);
	RUN_TEST(test_publish_state_rejects_a_document_that_does_not_fit);
	RUN_TEST(test_publish_state_respects_the_transport_message_bound);
	RUN_TEST(test_publish_state_requires_a_connection);
	RUN_TEST(
		test_reconnect_republishes_meta_availability_and_the_last_state);
	RUN_TEST(test_a_session_without_a_state_publishes_no_state_on_connect);
	RUN_TEST(test_deinit_publishes_offline_and_releases_the_transport);
	RUN_TEST(test_deinit_is_idempotent);
	RUN_TEST(test_reinit_after_deinit_starts_a_new_session);
	RUN_TEST(test_on_command_requires_initialization);
	RUN_TEST(
		test_on_command_subscribes_persistently_to_the_command_filter);
	RUN_TEST(test_command_is_delivered_and_answered);
	RUN_TEST(test_deferred_command_result_preserves_correlation_and_idempotency);
	RUN_TEST(test_command_without_params_delivers_an_empty_object);
	RUN_TEST(test_rejected_command_carries_the_reason_and_response);
	RUN_TEST(test_unhandled_command_is_answered_unknown_command);
	RUN_TEST(test_a_command_name_over_the_bound_is_answered_unknown_command);
	RUN_TEST(test_a_command_without_a_handler_is_answered_unknown_command);
	RUN_TEST(test_a_deferred_command_not_completed_in_time_is_answered_timeout);
	RUN_TEST(test_an_outage_neither_loses_nor_falsifies_a_result);
	RUN_TEST(test_an_uncompleted_command_times_out_after_the_reconnect);
	RUN_TEST(test_a_held_completion_repeated_after_its_deadline_succeeds);
	RUN_TEST(test_a_revived_child_releases_its_tracked_clears);
	RUN_TEST(test_a_restarted_removal_releases_its_sibling_tickets);
	RUN_TEST(test_a_completion_after_the_deadline_is_ignored);
	RUN_TEST(test_a_completion_without_a_session_can_be_repeated);
	RUN_TEST(test_a_held_completion_is_published_at_the_deadline);
	RUN_TEST(test_malformed_command_envelopes_are_rejected);
	RUN_TEST(test_command_with_an_embedded_nul_is_rejected);
	RUN_TEST(test_command_echoes_a_long_corr_id_completely);
	RUN_TEST(test_a_command_larger_than_512_bytes_is_accepted);
	RUN_TEST(test_command_corr_id_longer_than_half_a_message_is_accepted);
	RUN_TEST(test_command_result_preserves_every_json_response_value);
	RUN_TEST(test_a_handler_response_that_is_not_json_reports_an_error);
	RUN_TEST(test_maximum_length_ids_and_command_name_get_a_result);
	RUN_TEST(test_duplicate_command_is_answered_from_the_window);
	RUN_TEST(test_duplicate_of_a_rejected_command_repeats_the_rejection);
	RUN_TEST(test_duplicate_of_an_invalid_response_repeats_the_error);
	RUN_TEST(test_duplicate_of_an_unhandled_command_is_not_delivered);
	RUN_TEST(test_command_window_keeps_only_the_last_commands);
	RUN_TEST(
		test_duplicate_of_a_long_command_id_is_answered_from_the_window);
	RUN_TEST(test_a_new_session_starts_with_an_empty_window);
	RUN_TEST(test_command_after_its_expiry_is_rejected);
	RUN_TEST(
		test_duplicate_of_an_expired_command_is_answered_from_the_window);
	RUN_TEST(test_expiry_is_not_checked_before_the_first_heartbeat);
	RUN_TEST(test_documents_carry_the_uptime_until_a_heartbeat_arrives);
	RUN_TEST(
		test_a_snapshot_beside_a_heartbeat_in_flight_stays_one_point_in_time);
	RUN_TEST(test_controller_heartbeat_is_subscribed_and_delivered);
	RUN_TEST(test_controller_heartbeat_listeners_are_independent);
	RUN_TEST(test_malformed_heartbeat_is_ignored);
	RUN_TEST(test_heartbeat_with_an_embedded_nul_is_ignored);
	RUN_TEST(test_heartbeat_is_not_subscribed_without_a_room_id);
	RUN_TEST(test_init_rejects_an_unusable_room_id);
	RUN_TEST(test_publish_event_builds_the_event_payload);
	RUN_TEST(test_publish_event_requires_a_valid_argument);
	RUN_TEST(test_publish_event_requires_a_connection);
	RUN_TEST(test_event_is_refused_whole_when_a_member_cannot_be_built);
	RUN_TEST(test_event_sequence_is_not_wrapped_to_the_first_event);
	RUN_TEST(test_boot_id_of_the_platform_differs_between_equal_uptimes);
	RUN_TEST(test_removing_a_listener_waits_for_its_running_call);
	RUN_TEST(test_a_listener_may_remove_itself);
	RUN_TEST(test_listeners_come_and_go_while_heartbeats_arrive);
	RUN_TEST(test_an_event_in_flight_keeps_its_sequence_number_to_itself);
	RUN_TEST(test_two_publishing_threads_never_share_a_sequence_number);
	RUN_TEST(test_health_payload_reports_uptime_and_reconnects);
	RUN_TEST(test_health_reports_the_free_heap_when_the_platform_offers_it);
	RUN_TEST(test_health_is_published_periodically);
	RUN_TEST(test_health_period_zero_publishes_nothing);
	RUN_TEST(
		test_deinit_waits_for_a_running_health_publication_and_reinit_is_consistent);
	RUN_TEST(
		test_health_snapshot_beside_a_heartbeat_in_flight_stays_one_point_in_time);
	RUN_TEST(
		test_deinit_retries_a_failed_health_timer_delete_until_it_clears);
	RUN_TEST(
		test_start_failure_followed_by_a_delete_failure_keeps_the_timer_for_deinit);
	RUN_TEST(
		test_deinit_from_the_health_callback_is_refused_and_keeps_the_session);
	RUN_TEST(test_child_calls_require_initialization);
	RUN_TEST(test_child_registration_is_validated_and_bounded);
	RUN_TEST(
		test_child_is_its_own_device_with_meta_availability_and_state);
	RUN_TEST(test_unsupported_child_has_empty_entities_and_meta_flag);
	RUN_TEST(test_child_of_another_revision_says_so_in_meta);
	RUN_TEST(test_children_are_reannounced_after_a_reconnect);
	RUN_TEST(test_reconnect_announcements_survive_a_full_transport_queue);
	RUN_TEST(test_removal_while_disconnected_is_finished_on_reconnect);
	RUN_TEST(test_removal_cleanup_retries_a_partial_publish_failure);
	RUN_TEST(test_removal_cleanup_retries_a_refused_offline_publication);
	RUN_TEST(test_child_command_topic_parsing_is_strict);
	RUN_TEST(test_every_child_has_its_own_command_subscription);
	RUN_TEST(test_status_counts_the_refused_subscriptions);
	RUN_TEST(test_child_commands_are_routed_by_device);
	RUN_TEST(test_removing_a_child_publishes_offline_and_clears_retained);
	RUN_TEST(test_deinit_marks_children_offline);
	RUN_TEST(test_a_refused_child_event_is_retried_by_the_pending_pump);
	RUN_TEST(test_a_child_update_waits_for_the_flush_of_the_retry_timer);
	RUN_TEST(test_command_survives_removal_and_slot_reuse);
	RUN_TEST(test_child_command_waits_for_a_parked_announcement_flush);
	RUN_TEST(test_unregistering_the_child_handler_waits_for_dispatch);
	RUN_TEST(test_removal_on_a_dying_link_is_sent_again_on_the_next_connect);
	RUN_TEST(test_a_child_comes_back_before_its_removal_is_acknowledged);
	RUN_TEST(test_timer_callbacks_do_not_wait_for_a_command_handler);
	return UNITY_END();
}
