/**
 *******************************************************************************
 * @file    nodered_integration.c
 * @brief   Node-RED bridge (hq/v1 topic contract) implementation of
 *          hq_integration.h
 *
 * The component is the third implementation of the integration contract and
 * owns the hq/v1 topic namespace: meta, availability and state under
 * hq/v1/<site_id>/<device_id>/. This build of the component implements the
 * session half of the contract:
 *
 *   - init          -> configuration validation, the availability last will
 *                      (mqtt_app_set_will()) and the broker session,
 *   - on connect    -> `meta` (retained), `availability` = `online` (retained)
 *                      and the last state document (retained), in that order,
 *                      on every (re)connect,
 *   - publish_state -> the caller's document wrapped into the `state_payload`
 *                      envelope of contracts/mqtt.asyncapi.yaml, retained,
 *   - on_command    -> the persistent subscription of
 *                      `hq/v1/<site_id>/<device_id>/cmd/+`; every command is
 *                      checked against the `command_payload` envelope, handed
 *                      to the registered handler with its `params` object and
 *                      answered on `.../cmd/<name>/res` with a
 *                      `command_result_payload`,
 *   - deinit        -> `offline` (retained) and the MQTT DISCONNECT,
 *   - status        -> READY once `meta` has been published for the session.
 *
 * The state document
 * ------------------
 * hq_integration_publish_state() takes the entity states of the device, keyed
 * by entity instance identifier:
 *
 *     { "out1": { "on": true }, "in1": { "active": false } }
 *
 * and publishes the state_payload envelope around them:
 *
 *     { "v": 1, "ts": 1234, "failsafe": false,
 *       "entities": { "out1": { "on": true }, "in1": { "active": false } } }
 *
 * The two device-wide members of the envelope that the adapter cannot know are
 * lifted out of the caller's document when it carries them: a boolean
 * `failsafe` and an object `params` (both reserved names). Every other member
 * of the document is the `entities` object of the envelope.
 *
 * `ts` is the device clock in milliseconds. The wall clock of the contract
 * (milliseconds since the Unix epoch, taken from the game-controller heartbeat
 * once it is consumed) is added on top of it when that clock exists.
 *
 * Events, the game-controller heartbeat and child devices belong to the
 * following work packages of this component: the calls that need them answer
 * #HQ_INTEGRATION_ERR_UNSUPPORTED.
 *
 * The transport is plaintext `mqtt://`: TLS and per-device certificates are
 * outside the POC (docs/ESCAPE_ROOM_POC.md §1.3), so a TLS endpoint is rejected
 * instead of being negotiated without verification.
 *******************************************************************************
 */

#include "hq_integration.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "hq_config.h"
#include "mqtt_app.h"
#include "mqtt_config.h"
#include "osal_log.h"
#include "osal_task.h"

/* ------------------------------------------------------------------------- */
/* Bounds and defaults                                                       */
/* ------------------------------------------------------------------------- */

/** QoS of the retained meta, availability and state publications. */
#define NODERED_PUBLISH_QOS 1

/** QoS of the command subscription and of the command result publications. */
#define NODERED_COMMAND_QOS 1

#ifndef CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#define CONFIG_MQTT_APP_MESSAGE_MAX_LEN 1536
#endif

/**
 * Longest command payload accepted from the broker: one MQTT message
 * (#CONFIG_MQTT_APP_MESSAGE_MAX_LEN includes the NUL), the bound the transport
 * itself enforces on what it delivers, so no valid command is refused because
 * of a smaller local limit.
 */
#define NODERED_COMMAND_PAYLOAD_MAX_BYTES ((size_t)CONFIG_MQTT_APP_MESSAGE_MAX_LEN)

/**
 * Bound of the correlation identifier echoed in a command result: the complete
 * incoming transport message. A `corr_id` that arrives in a valid envelope is
 * decoded by cJSON from that message, and JSON decoding never expands a string
 * (escapes and `\u` escapes only shrink), so no valid identifier is refused by
 * a smaller local limit. A result that then no longer fits one message is a
 * publication-size problem of the transport, not of the command.
 */
#define NODERED_CORR_ID_MAX_LEN (NODERED_COMMAND_PAYLOAD_MAX_BYTES - 1u)

/** Default keepalive when the configuration does not name one. */
#define NODERED_DEFAULT_KEEPALIVE_SEC 60u

#define NODERED_DEFAULT_RECONNECT_INITIAL_DELAY_MS 30000u
#define NODERED_DEFAULT_RECONNECT_MAX_DELAY_MS 300000u

/** Site namespace of the topic contract when the configuration is silent. */
#define NODERED_DEFAULT_SITE_ID "default"

/** Availability messages of the device availability topic. */
#define NODERED_AVAILABILITY_ONLINE "online"
#define NODERED_AVAILABILITY_OFFLINE "offline"

/**
 * Time the transport gets to flush the `offline` availability message of the
 * clean shutdown before the session is stopped.
 *
 * The availability topic is reported at both ends of a session: an unclean loss
 * by the broker last will (register_availability_will()), the orderly shutdown
 * by an explicit publication, because the MQTT DISCONNECT that ends the session
 * suppresses the will. The clean message is queued, so the transport is given
 * this bounded window to put it on the wire: MQTT has no notion of "flush"
 * beyond that.
 */
#define NODERED_OFFLINE_FLUSH_MS 100u

/**
 * Length of one topic of the device namespace (`hq/v1/<site>/<id>/...`),
 * including the command result topic with maximum-length ids and command name.
 * Matches the topic bound of the MQTT transport.
 */
#define NODERED_TOPIC_MAX_LEN 256u

/** Room the envelope members around the caller's document take at most. */
#define NODERED_ENVELOPE_OVERHEAD_BYTES 128u

/**
 * Bound (including the NUL) of one state_payload document: the caller's
 * document (#HQ_INTEGRATION_STATE_MAX_BYTES) plus the members of the envelope
 * around it (`v`, `ts`, `failsafe`, `params`), but never more than the MQTT
 * client can publish (`MQTT_APP_MESSAGE_MAX_LEN`,
 * CONFIG_MQTT_APP_MESSAGE_MAX_LEN includes the NUL). A larger document would
 * always fail the publication on the wire, so publish_state() rejects it with
 * #HQ_INTEGRATION_ERR_INVALID_ARGUMENT and keeps the last valid state instead
 * of caching a document the reconnect could not republish.
 */
#if CONFIG_MQTT_APP_MESSAGE_MAX_LEN < \
	(HQ_INTEGRATION_STATE_MAX_BYTES + NODERED_ENVELOPE_OVERHEAD_BYTES)
#define NODERED_STATE_PAYLOAD_MAX_BYTES CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#else
#define NODERED_STATE_PAYLOAD_MAX_BYTES \
	(HQ_INTEGRATION_STATE_MAX_BYTES + NODERED_ENVELOPE_OVERHEAD_BYTES)
#endif

/** Bound of the contract revision (`HQ_CONTRACT_<ID>_REV`: 8 hex digits). */
#define NODERED_CONTRACT_REV_MAX_LEN 16u

/** Bound of the `entities` array of the meta payload. */
#define NODERED_META_ENTITIES_MAX_BYTES 1024u

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

typedef struct nodered_integration_state {
	bool initialized;
	bool mqtt_started;
	bool connected;
	/** Has the meta document of this session been published? Defines READY. */
	bool meta_published;
	int32_t last_error;
	uint32_t published_states;
	uint32_t received_commands;
	char endpoint[HQ_INTEGRATION_ENDPOINT_MAX_LEN + 1u];
	char integration_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char credential[HQ_INTEGRATION_CREDENTIAL_MAX_LEN + 1u];
	char device_name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char site_id[HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	char device_type[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char contract_rev[NODERED_CONTRACT_REV_MAX_LEN + 1u];
	char fw_version[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	/** `entities` array of the meta payload, as the application passed it. */
	char meta_entities_json[NODERED_META_ENTITIES_MAX_BYTES];
	char meta_topic[NODERED_TOPIC_MAX_LEN];
	char availability_topic[NODERED_TOPIC_MAX_LEN];
	char state_topic[NODERED_TOPIC_MAX_LEN];
	/** Filter of the device command subscription. */
	char command_filter[NODERED_TOPIC_MAX_LEN];
	/** Was the persistent command subscription registered? */
	bool command_subscribed;
	hq_integration_command_fn_t command_handler;
	void *command_user_data;
	/**
	 * The state document of the last publish_state(), published again on
	 * every connect so a consumer that missed it rebuilds its view.
	 */
	char last_state[NODERED_STATE_PAYLOAD_MAX_BYTES];
} nodered_integration_state_t;

static nodered_integration_state_t s_integration;

/**
 * Scratch of the command being dispatched. The buffers are static because they
 * are transport-sized: the transport delivers one message at a time from its
 * poll context, so a single buffer is enough and the poll task stack does not
 * carry a message-sized frame.
 */
static char s_command_payload[NODERED_COMMAND_PAYLOAD_MAX_BYTES];
static char s_command_corr_id[NODERED_CORR_ID_MAX_LEN + 1u];

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool copy_string(char *destination, size_t capacity, const char *source)
{
	size_t length;

	if (source == NULL) {
		destination[0] = '\0';
		return true;
	}

	length = strlen(source);
	if (length >= capacity) {
		return false;
	}
	memcpy(destination, source, length + 1u);
	return true;
}

static bool is_blank(const char *value)
{
	return value == NULL || value[0] == '\0';
}

static void reset_state(void)
{
	memset(&s_integration, 0, sizeof(s_integration));
}

/**
 * Is @p value usable as the `site_id` or the `device_id` of a topic?
 *
 * The identifier of a device is `<prefix>-<hex of the base MAC>` and a site id
 * is a room or installation name, so lower-case letters, digits, `_` and `-`
 * are the whole alphabet; anything else (a `/`, a wildcard, a space) would
 * change the meaning of the topic it is pasted into.
 */
static bool topic_id_is_valid(const char *value)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}

	length = strlen(value);
	for (size_t i = 0; i < length; i++) {
		char c = value[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-')) {
			return false;
		}
	}

	return true;
}

/**
 * Is the endpoint a URI this integration can use?
 *
 * The bridge speaks the plaintext MQTT session of the POC (local broker, no
 * per-device certificates). A TLS endpoint is refused during init instead of
 * being negotiated without verification.
 */
static bool endpoint_is_supported(const char *endpoint)
{
	return strncmp(endpoint, "mqtt://", strlen("mqtt://")) == 0;
}

/** Does the configuration carry TLS material at all? */
static bool tls_material_given(const hq_integration_config_t *config)
{
	return !is_blank(config->ca_path) ||
	       !is_blank(config->client_cert_path) ||
	       !is_blank(config->client_key_path);
}

/**
 * Is the `entities` member of the meta payload a JSON array?
 *
 * The member is optional (an empty array is published when it is absent), but a
 * document that is not an array would put a member into the payload that the
 * contract of `meta_payload` does not allow.
 */
static bool meta_entities_are_valid(const char *json)
{
	cJSON *entities;
	bool valid;

	if (is_blank(json)) {
		return true;
	}

	entities = cJSON_ParseWithOpts(json, NULL, true);
	valid = entities != NULL && cJSON_IsArray(entities);
	cJSON_Delete(entities);

	return valid;
}

/** Build the three topics of the device namespace from site and device id. */
static bool build_topics(void)
{
	int written;

	written = snprintf(s_integration.meta_topic,
			   sizeof(s_integration.meta_topic), "hq/v1/%s/%s/meta",
			   s_integration.site_id, s_integration.integration_id);
	if (written < 0 || (size_t)written >= sizeof(s_integration.meta_topic)) {
		return false;
	}

	written = snprintf(s_integration.availability_topic,
			   sizeof(s_integration.availability_topic),
			   "hq/v1/%s/%s/availability", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 ||
	    (size_t)written >= sizeof(s_integration.availability_topic)) {
		return false;
	}

	written = snprintf(s_integration.state_topic,
			   sizeof(s_integration.state_topic),
			   "hq/v1/%s/%s/state", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 || (size_t)written >= sizeof(s_integration.state_topic)) {
		return false;
	}

	written = snprintf(s_integration.command_filter,
			   sizeof(s_integration.command_filter),
			   "hq/v1/%s/%s/cmd/+", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 ||
	    (size_t)written >= sizeof(s_integration.command_filter)) {
		return false;
	}

	return true;
}

/**
 * Configure the broker session of a plaintext endpoint: the integration id is
 * the MQTT client id; with a credential it is also the user name and the
 * credential is the password. A blank credential selects an unauthenticated
 * session (both user name and password stay empty).
 */
static bool configure_transport(void)
{
	/* The bridge is not the verified owner of the session, so it closes any
	 * snapshot/gate a previous apply (another integration, a product) left
	 * behind: a stale fail-closed gate must not block this session's own
	 * apply-config path. */
	mqtt_config_invalidate_verified();
	mqtt_config_init();
	return mqtt_config_set_string(s_integration.endpoint,
				      MQTT_CONFIG_VALUE_ADDRESS) &&
	       mqtt_config_set_string(s_integration.integration_id,
				      MQTT_CONFIG_VALUE_CLIENT_ID) &&
	       mqtt_config_set_string(
		       is_blank(s_integration.credential) ?
			       "" :
			       s_integration.integration_id,
		       MQTT_CONFIG_VALUE_USERNAME) &&
	       mqtt_config_set_string(
		       is_blank(s_integration.credential) ?
			       "" :
			       s_integration.credential,
		       MQTT_CONFIG_VALUE_PASSWORD) &&
	       mqtt_config_set_bool(false, MQTT_CONFIG_VALUE_SSL);
}

/* ------------------------------------------------------------------------- */
/* Publications                                                              */
/* ------------------------------------------------------------------------- */

/** Publish @p payload on @p topic as the retained message of the topic. */
static bool publish_retained(const char *topic, const char *payload)
{
	if (!mqtt_app_publish(topic, payload, NODERED_PUBLISH_QOS, true)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		return false;
	}

	return true;
}

/**
 * Publish the availability message of the device (contract
 * `device_availability`: "online" / "offline").
 */
static void publish_availability(const char *message)
{
	if (!s_integration.connected ||
	    s_integration.availability_topic[0] == '\0') {
		return;
	}

	if (!mqtt_app_publish(s_integration.availability_topic, message,
			      NODERED_PUBLISH_QOS, true)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
	}
}

/**
 * Register the broker last will of the device availability topic.
 *
 * The will is a CONNECT property, so it is registered before the transport
 * starts the session; the platform keeps the registration across connects, so
 * every reconnect of this device carries it. It is the unclean half of the
 * availability contract: the broker publishes `offline` (retained, at the QoS
 * of every other availability publication) when the session ends without an
 * MQTT DISCONNECT, which a power cut, a panic or an RF loss never sends.
 *
 * A clean shutdown still publishes `offline` itself, because the DISCONNECT the
 * transport sends suppresses the will (see hq_integration_deinit()).
 *
 * @return true when the platform accepted the will.
 */
static bool register_availability_will(void)
{
	mqtt_will_t will;

	if (s_integration.availability_topic[0] == '\0') {
		return false;
	}

	memset(&will, 0, sizeof(will));
	will.topic = s_integration.availability_topic;
	will.payload = NODERED_AVAILABILITY_OFFLINE;
	will.qos = NODERED_PUBLISH_QOS;
	will.retain = true;

	if (!mqtt_app_set_will(&will)) {
		osal_log_warning("[nodered] availability last will rejected");
		return false;
	}

	osal_log_info("[nodered] availability last will %s -> %s", will.topic,
		      will.payload);
	return true;
}

/**
 * Build the `meta` document of this firmware variant.
 *
 * `meta` describes the device contract, not its run time, so it carries no
 * timestamp and is the same document on every connect.
 *
 * @param[out] out_payload Heap string of the document; the caller releases it
 *                         with cJSON_free().
 *
 * @return true when the document was built.
 */
static bool build_meta_payload(char **out_payload)
{
	cJSON *root;
	cJSON *entities;
	char *printed;

	root = cJSON_CreateObject();
	if (root == NULL) {
		return false;
	}

	(void)cJSON_AddNumberToObject(root, "v", 1);
	(void)cJSON_AddStringToObject(root, "device_type",
				      s_integration.device_type);
	(void)cJSON_AddStringToObject(root, "contract_rev",
				      s_integration.contract_rev);
	(void)cJSON_AddStringToObject(root, "fw_version",
				      s_integration.fw_version);
	(void)cJSON_AddStringToObject(root, "name", s_integration.device_name);

	entities = s_integration.meta_entities_json[0] != '\0' ?
			   cJSON_ParseWithOpts(s_integration.meta_entities_json,
					       NULL, true) :
			   cJSON_CreateArray();
	if (entities == NULL) {
		cJSON_Delete(root);
		return false;
	}
	if (cJSON_AddItemToObject(root, "entities", entities) == 0) {
		cJSON_Delete(entities);
		cJSON_Delete(root);
		return false;
	}

	printed = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (printed == NULL) {
		return false;
	}

	*out_payload = printed;
	return true;
}

/**
 * Wrap the entity states @p state_json into the state_payload envelope.
 *
 * The caller's document is the `entities` object of the envelope; a boolean
 * `failsafe` and an object `params` member of it are the device-wide members
 * of the envelope and are lifted out (see the file header).
 *
 * @param[in]  state_json Entity states of the device, a JSON object.
 * @param[out] out        Buffer that receives the envelope.
 * @param[in]  capacity   Size of @p out.
 *
 * @return #HQ_INTEGRATION_OK, #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for a
 *         document that is not a JSON object, for a malformed device-wide
 *         member or for a document that does not fit @p capacity, or
 *         #HQ_INTEGRATION_ERR_NO_RESOURCE when no memory was available.
 */
static hq_integration_result_t build_state_payload(const char *state_json,
						   char *out, size_t capacity)
{
	cJSON *entities;
	cJSON *envelope = NULL;
	cJSON *failsafe;
	cJSON *params = NULL;
	char *printed = NULL;
	bool failsafe_value = false;
	hq_integration_result_t result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;

	entities = cJSON_ParseWithOpts(state_json, NULL, true);
	if (entities == NULL || !cJSON_IsObject(entities)) {
		cJSON_Delete(entities);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	failsafe = cJSON_DetachItemFromObjectCaseSensitive(entities,
							   "failsafe");
	if (failsafe != NULL) {
		if (!cJSON_IsBool(failsafe)) {
			cJSON_Delete(failsafe);
			goto done;
		}
		failsafe_value = cJSON_IsTrue(failsafe);
		cJSON_Delete(failsafe);
	}

	params = cJSON_DetachItemFromObjectCaseSensitive(entities, "params");
	if (params != NULL && !cJSON_IsObject(params)) {
		goto done;
	}

	envelope = cJSON_CreateObject();
	if (envelope == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}

	(void)cJSON_AddNumberToObject(envelope, "v", 1);
	(void)cJSON_AddNumberToObject(envelope, "ts",
				      (double)osal_task_get_time_ms());
	(void)cJSON_AddBoolToObject(envelope, "failsafe", failsafe_value);
	if (cJSON_AddItemToObject(envelope, "entities", entities) == 0) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	entities = NULL; /* the envelope owns it now. */
	if (params != NULL &&
	    cJSON_AddItemToObject(envelope, "params", params) == 0) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	params = NULL; /* the envelope owns it now. */

	printed = cJSON_PrintUnformatted(envelope);
	if (printed == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}

	/* The size is checked before anything is written, so a document that does
	 * not fit cannot overwrite the last state the device published. */
	if (strlen(printed) >= capacity) {
		result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		goto done;
	}
	memcpy(out, printed, strlen(printed) + 1u);

	result = HQ_INTEGRATION_OK;

done:
	cJSON_Delete(params);
	cJSON_Delete(envelope);
	cJSON_Delete(entities);
	cJSON_free(printed);
	return result;
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * Match @p topic against the device command filter
 * (`hq/v1/<site>/<id>/cmd/+`) and return the command name.
 *
 * The filter matches one topic level, so the name may not contain a `/` and
 * may not be empty.
 */
static bool match_command_topic(const char *topic, const char **name)
{
	const char *filter = s_integration.command_filter;
	size_t prefix_length;
	const char *rest;

	if (topic == NULL || name == NULL || filter[0] == '\0') {
		return false;
	}

	prefix_length = strlen(filter);
	if (prefix_length < 2u || filter[prefix_length - 1u] != '+') {
		return false;
	}
	/* The part before the wildcard is the literal topic prefix (".../cmd/"). */
	prefix_length -= 1u;
	if (strncmp(topic, filter, prefix_length) != 0) {
		return false;
	}

	rest = topic + prefix_length;
	if (rest[0] == '\0' || strchr(rest, '/') != NULL) {
		return false;
	}

	*name = rest;
	return true;
}

static bool copy_command_payload(const char *message, size_t message_len,
				 char *buffer, size_t buffer_size)
{
	if (buffer_size == 0u) {
		return false;
	}
	if (message == NULL) {
		buffer[0] = '\0';
		return true;
	}
	if (message_len >= buffer_size) {
		return false;
	}
	memcpy(buffer, message, message_len);
	buffer[message_len] = '\0';
	return true;
}

static bool extract_corr_id(const cJSON *root, char *out, size_t out_size)
{
	const cJSON *member;
	size_t length;

	if (out_size == 0u) {
		return false;
	}
	out[0] = '\0';
	member = cJSON_GetObjectItemCaseSensitive(root, "corr_id");
	if (!cJSON_IsString(member) || member->valuestring == NULL) {
		return true;
	}
	length = strlen(member->valuestring);
	if (length >= out_size) {
		/* Unreachable for a message the transport delivers (the output is
		 * sized from the complete message), but keep the longest prefix
		 * so a defensive rejection is still correlatable. */
		memcpy(out, member->valuestring, out_size - 1u);
		out[out_size - 1u] = '\0';
		return false;
	}
	memcpy(out, member->valuestring, length);
	out[length] = '\0';
	return true;
}

static bool number_is_integer(const cJSON *member)
{
	double value;
	long long whole;

	if (member == NULL || !cJSON_IsNumber(member)) {
		return false;
	}
	value = member->valuedouble;
	if (!(value >= -9007199254740992.0 && value <= 9007199254740992.0)) {
		return false;
	}
	whole = (long long)value;
	return (double)whole == value;
}

static bool command_member_is_known(const char *name)
{
	return strcmp(name, "v") == 0 || strcmp(name, "ts") == 0 ||
	       strcmp(name, "command_id") == 0 ||
	       strcmp(name, "corr_id") == 0 ||
	       strcmp(name, "expires_at") == 0 ||
	       strcmp(name, "params") == 0;
}

/**
 * Validate the command_payload envelope of contracts/mqtt.asyncapi.yaml.
 *
 * The command_id and corr_id members are the identity of a command and its
 * result; `v` is the schema version. An unknown version or a missing identity
 * must be answered with a negative result instead of reaching the handler.
 *
 * @param[in]  root       Parsed payload document.
 * @param[out] params_out The optional `params` object, or NULL when absent. It
 *                        stays owned by @p root.
 *
 * @return NULL when the document is valid, otherwise a short description of
 *         the envelope error.
 */
static const char *validate_command_envelope(const cJSON *root,
					     const cJSON **params_out)
{
	const cJSON *v;
	const cJSON *command_id;
	const cJSON *corr_id;
	const cJSON *ts;
	const cJSON *expires_at;
	const cJSON *params;
	const cJSON *member;

	if (!cJSON_IsObject(root)) {
		return "command payload is not a JSON object";
	}

	v = cJSON_GetObjectItemCaseSensitive(root, "v");
	if (!number_is_integer(v) || v->valuedouble != 1.0) {
		return "unsupported command payload version";
	}

	command_id = cJSON_GetObjectItemCaseSensitive(root, "command_id");
	if (!cJSON_IsString(command_id) || command_id->valuestring == NULL ||
	    command_id->valuestring[0] == '\0') {
		return "missing command_id";
	}

	corr_id = cJSON_GetObjectItemCaseSensitive(root, "corr_id");
	if (!cJSON_IsString(corr_id) || corr_id->valuestring == NULL ||
	    corr_id->valuestring[0] == '\0') {
		return "missing corr_id";
	}

	ts = cJSON_GetObjectItemCaseSensitive(root, "ts");
	if (ts == NULL) {
		return "missing ts";
	}
	if (!number_is_integer(ts)) {
		return "malformed ts";
	}

	expires_at = cJSON_GetObjectItemCaseSensitive(root, "expires_at");
	if (expires_at == NULL) {
		return "missing expires_at";
	}
	if (!number_is_integer(expires_at)) {
		return "malformed expires_at";
	}

	params = cJSON_GetObjectItemCaseSensitive(root, "params");
	if (params != NULL && !cJSON_IsObject(params)) {
		return "malformed params";
	}

	for (member = root->child; member != NULL; member = member->next) {
		if (member->string == NULL ||
		    !command_member_is_known(member->string)) {
			return "unknown command payload member";
		}
	}

	if (params_out != NULL) {
		*params_out = params;
	}
	return NULL;
}

/**
 * Publish a command_result_payload on `.../cmd/<name>/res`.
 *
 * The result carries the envelope members of the contract (`v`, `ts`,
 * `corr_id`, `ok`, `code`, optional `error`) and the handler's answer as the
 * nested `response` member: any JSON value, owned by this function from the
 * call on. A string `code` in an object response takes precedence over the
 * default @p code and a string `error` over @p error.
 */
static void publish_command_result(const char *name, const char *corr_id,
				   bool ok, const char *code, const char *error,
				   cJSON *response)
{
	char topic[NODERED_TOPIC_MAX_LEN];
	cJSON *result;
	const char *effective_code = code;
	const char *effective_error = error;
	char *printed;
	int written;

	written = snprintf(topic, sizeof(topic), "hq/v1/%s/%s/cmd/%s/res",
			   s_integration.site_id,
			   s_integration.integration_id, name);
	if (written < 0 || (size_t)written >= sizeof(topic)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		cJSON_Delete(response);
		osal_log_warning("[nodered] command result topic too long");
		return;
	}

	if (cJSON_IsObject(response)) {
		const cJSON *code_member =
			cJSON_GetObjectItemCaseSensitive(response, "code");
		const cJSON *error_member =
			cJSON_GetObjectItemCaseSensitive(response, "error");

		if (cJSON_IsString(code_member) &&
		    code_member->valuestring != NULL &&
		    code_member->valuestring[0] != '\0') {
			effective_code = code_member->valuestring;
		}
		if (cJSON_IsString(error_member) &&
		    error_member->valuestring != NULL &&
		    error_member->valuestring[0] != '\0') {
			effective_error = error_member->valuestring;
		}
	}

	result = cJSON_CreateObject();
	if (result == NULL) {
		cJSON_Delete(response);
		return;
	}

	(void)cJSON_AddNumberToObject(result, "v", 1);
	(void)cJSON_AddNumberToObject(result, "ts",
				      (double)osal_task_get_time_ms());
	(void)cJSON_AddStringToObject(result, "corr_id", corr_id);
	(void)cJSON_AddBoolToObject(result, "ok", ok);
	(void)cJSON_AddStringToObject(result, "code",
				      effective_code != NULL ? effective_code :
							       "");
	if (effective_error != NULL) {
		(void)cJSON_AddStringToObject(result, "error",
					      effective_error);
	}
	if (response != NULL) {
		(void)cJSON_AddItemToObject(result, "response", response);
	}

	printed = cJSON_PrintUnformatted(result);
	cJSON_Delete(result);
	if (printed == NULL) {
		s_integration.last_error = HQ_INTEGRATION_ERR_NO_RESOURCE;
		return;
	}

	if (!mqtt_app_publish(topic, printed, NODERED_COMMAND_QOS, false)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		osal_log_warning(
			"[nodered] command result publication failed (len=%u)",
			(unsigned)strlen(printed));
	}
	cJSON_free(printed);
}

static void nodered_integration_on_message(const char *topic,
					   const char *message,
					   size_t message_len)
{
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	hq_integration_command_t command;
	hq_integration_command_result_t result;
	const cJSON *params = NULL;
	const char *params_json = "{}";
	const char *name = NULL;
	const char *error;
	cJSON *root = NULL;
	cJSON *response_json = NULL;
	char *params_printed = NULL;
	size_t name_length;

	if (!match_command_topic(topic, &name)) {
		return;
	}
	name_length = strlen(name);
	if (name_length == 0u ||
	    name_length > HQ_INTEGRATION_COMMAND_NAME_MAX_LEN) {
		osal_log_warning("[nodered] command name rejected (len=%u)",
				 (unsigned)name_length);
		return;
	}

	s_command_corr_id[0] = '\0';
	if (!copy_command_payload(message, message_len, s_command_payload,
				  sizeof(s_command_payload))) {
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "command payload too large",
				       NULL);
		return;
	}

	root = cJSON_ParseWithOpts(s_command_payload, NULL, true);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "malformed command envelope",
				       NULL);
		return;
	}
	if (!extract_corr_id(root, s_command_corr_id,
			    sizeof(s_command_corr_id))) {
		cJSON_Delete(root);
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "corr_id too long", NULL);
		return;
	}

	error = validate_command_envelope(root, &params);
	if (error != NULL) {
		cJSON_Delete(root);
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", error, NULL);
		return;
	}

	if (params != NULL) {
		params_printed = cJSON_PrintUnformatted(params);
		if (params_printed == NULL) {
			cJSON_Delete(root);
			publish_command_result(name, s_command_corr_id, false,
					       "malformed",
					       "command params unavailable",
					       NULL);
			return;
		}
		params_json = params_printed;
	}

	if (s_integration.command_handler == NULL) {
		cJSON_free(params_printed);
		cJSON_Delete(root);
		return;
	}

	memset(&command, 0, sizeof(command));
	command.name = name;
	command.payload_json = params_json;
	command.request_id = 0;
	memset(response, 0, sizeof(response));

	s_integration.received_commands++;
	result = s_integration.command_handler(
		&command, response, sizeof(response),
		s_integration.command_user_data);

	if (result == HQ_INTEGRATION_COMMAND_ACCEPTED ||
	    result == HQ_INTEGRATION_COMMAND_REJECTED) {
		if (response[0] != '\0') {
			response_json = cJSON_ParseWithOpts(response, NULL,
							    true);
		}
		if (response[0] != '\0' && response_json == NULL) {
			/* The handler answered with a document that is not
			 * JSON: publishing a result without it would report an
			 * outcome the handler never expressed, so the answer
			 * becomes a negative result instead. */
			osal_log_warning(
				"[nodered] handler response is not JSON");
			publish_command_result(name, s_command_corr_id, false,
					       "error",
					       "invalid handler response", NULL);
		} else if (result == HQ_INTEGRATION_COMMAND_ACCEPTED) {
			publish_command_result(name, s_command_corr_id, true,
					       "ok", NULL, response_json);
		} else {
			publish_command_result(name, s_command_corr_id, false,
					       "rejected", "rejected",
					       response_json);
		}
	}

	cJSON_free(params_printed);
	cJSON_Delete(root);
}

static bool ensure_command_subscription(void)
{
	if (s_integration.command_subscribed) {
		return true;
	}
	if (s_integration.command_filter[0] == '\0') {
		return false;
	}
	if (!mqtt_app_subscribe_persistent(s_integration.command_filter,
					   NODERED_COMMAND_QOS,
					   nodered_integration_on_message)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		osal_log_warning("[nodered] command subscription failed");
		return false;
	}
	s_integration.command_subscribed = true;
	return true;
}

static void drop_command_subscription(void)
{
	if (!s_integration.command_subscribed) {
		return;
	}
	(void)mqtt_app_unsubscribe_persistent(s_integration.command_filter);
	s_integration.command_subscribed = false;
}

/* ------------------------------------------------------------------------- */
/* Transport callbacks                                                       */
/* ------------------------------------------------------------------------- */

/**
 * Every (re)connect announces the device: `meta` first (a consumer learns what
 * the device is before anything it says changes), then `availability` = online,
 * then the last state document, so a consumer that was not listening during the
 * session rebuilds its view from the retained messages
 * (docs/ESCAPE_ROOM_POC.md §5.1).
 */
static void nodered_integration_on_connect(void)
{
	char *meta = NULL;

	s_integration.connected = true;
	s_integration.meta_published = false;
	s_integration.last_error = 0;

	osal_log_info("[nodered] connected to %s", s_integration.endpoint);

	if (build_meta_payload(&meta)) {
		if (publish_retained(s_integration.meta_topic, meta)) {
			s_integration.meta_published = true;
		}
		cJSON_free(meta);
	} else {
		s_integration.last_error = HQ_INTEGRATION_ERR_NO_RESOURCE;
	}

	publish_availability(NODERED_AVAILABILITY_ONLINE);

	if (s_integration.last_state[0] != '\0') {
		(void)publish_retained(s_integration.state_topic,
				       s_integration.last_state);
	}

	/* A persistent subscription is replayed by the transport on every
	 * connect; this retries a registration that failed while the handler was
	 * already registered. */
	if (s_integration.command_handler != NULL &&
	    !s_integration.command_subscribed) {
		(void)ensure_command_subscription();
	}
}

static void nodered_integration_on_disconnect(mqtt_disconnect_reason_t reason)
{
	(void)reason;

	s_integration.connected = false;
	s_integration.meta_published = false;

	osal_log_info("[nodered] disconnected from %s", s_integration.endpoint);
}

static void
nodered_integration_on_connect_failure(mqtt_connect_failure_reason_t reason)
{
	s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;

	osal_log_warning("[nodered] connect to %s failed (reason=%d)",
			 s_integration.endpoint, (int)reason);
}

/* ------------------------------------------------------------------------- */
/* hq_integration.h implementation                                           */
/* ------------------------------------------------------------------------- */

hq_integration_result_t
hq_integration_init(const hq_integration_config_t *config)
{
	mqtt_connection_policy_t policy;
	const char *device_name;
	const char *site_id;

	if (config == NULL || is_blank(config->endpoint) ||
	    is_blank(config->integration_id)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (s_integration.initialized) {
		return HQ_INTEGRATION_ERR_ALREADY_INITIALIZED;
	}

	if (!endpoint_is_supported(config->endpoint)) {
		osal_log_error("[nodered] unsupported endpoint '%s'",
			       config->endpoint);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* The transport buffers are MQTT_CONFIG_STR_SIZE including the NUL: a
	 * longer endpoint or credential would be truncated silently and connect
	 * to a different broker or authenticate with another password. */
	if (strlen(config->endpoint) >= MQTT_CONFIG_STR_SIZE ||
	    (!is_blank(config->credential) &&
	     strlen(config->credential) >= MQTT_CONFIG_STR_SIZE)) {
		osal_log_error("[nodered] endpoint or credential exceeds the "
			       "transport limit");
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* A plaintext session cannot use a CA or a client identity; a caller that
	 * passes one has a misconfiguration, not a no-op. */
	if (tls_material_given(config)) {
		osal_log_error("[nodered] TLS material on a plaintext endpoint");
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!topic_id_is_valid(config->integration_id)) {
		osal_log_error("[nodered] unusable device id '%s'",
			       config->integration_id);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	site_id = is_blank(config->site_id) ? NODERED_DEFAULT_SITE_ID :
					      config->site_id;
	if (!topic_id_is_valid(site_id)) {
		osal_log_error("[nodered] unusable site id '%s'", site_id);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!meta_entities_are_valid(config->meta_entities_json)) {
		osal_log_error("[nodered] meta entities are not a JSON array");
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	reset_state();

	device_name = is_blank(config->device_name) ? config->integration_id :
						      config->device_name;
	if (!copy_string(s_integration.endpoint, sizeof(s_integration.endpoint),
			 config->endpoint) ||
	    !copy_string(s_integration.integration_id,
			 sizeof(s_integration.integration_id),
			 config->integration_id) ||
	    !copy_string(s_integration.credential,
			 sizeof(s_integration.credential),
			 config->credential) ||
	    !copy_string(s_integration.device_name,
			 sizeof(s_integration.device_name), device_name) ||
	    !copy_string(s_integration.site_id, sizeof(s_integration.site_id),
			 site_id) ||
	    !copy_string(s_integration.device_type,
			 sizeof(s_integration.device_type),
			 config->device_type) ||
	    !copy_string(s_integration.contract_rev,
			 sizeof(s_integration.contract_rev),
			 config->contract_rev) ||
	    !copy_string(s_integration.fw_version,
			 sizeof(s_integration.fw_version),
			 config->fw_version) ||
	    !copy_string(s_integration.meta_entities_json,
			 sizeof(s_integration.meta_entities_json),
			 config->meta_entities_json)) {
		osal_log_error("[nodered] configuration value too long");
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!build_topics()) {
		osal_log_error("[nodered] topic namespace of '%s' is not usable",
			       s_integration.integration_id);
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* Broker session: the integration id is both the MQTT client id and the
	 * user name (hq_integration.h), the credential is the password. */
	if (!configure_transport()) {
		osal_log_error("[nodered] transport configuration rejected");
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	memset(&policy, 0, sizeof(policy));
	policy.keepalive_sec = config->keepalive_sec != 0u ?
				       config->keepalive_sec :
				       NODERED_DEFAULT_KEEPALIVE_SEC;
	policy.reconnect_initial_delay_ms =
		NODERED_DEFAULT_RECONNECT_INITIAL_DELAY_MS;
	policy.reconnect_max_delay_ms = NODERED_DEFAULT_RECONNECT_MAX_DELAY_MS;
	policy.reconnect_exponential_backoff = false;
	mqtt_app_set_connection_policy(&policy);

	mqtt_app_set_connect_callback(nodered_integration_on_connect);
	mqtt_app_set_disconnect_callback(nodered_integration_on_disconnect);
	mqtt_app_set_connect_failure_callback(
		nodered_integration_on_connect_failure);

	/* The availability will belongs to the session this init is about to
	 * start, so it is registered before mqtt_app_init() (a CONNECT property,
	 * see register_availability_will()). Without the will an unclean loss of
	 * the session would leave the device online forever, so a rejected will
	 * fails the init instead of starting a session without one. */
	if (!register_availability_will()) {
		mqtt_app_set_connect_callback(NULL);
		mqtt_app_set_disconnect_callback(NULL);
		mqtt_app_set_connect_failure_callback(NULL);
		reset_state();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	/* The transport may report the connection synchronously (a mock or an
	 * already open session), so the state is initialized before the start. */
	s_integration.initialized = true;
	s_integration.last_error = 0;
	mqtt_app_init();
	s_integration.mqtt_started = true;
	s_integration.connected = mqtt_app_is_connected();

	osal_log_info("[nodered] initialized (id=%s, site=%s, endpoint=%s)",
		      s_integration.integration_id, s_integration.site_id,
		      s_integration.endpoint);
	return HQ_INTEGRATION_OK;
}

void hq_integration_deinit(void)
{
	if (s_integration.initialized && s_integration.mqtt_started) {
		/* The clean half of the availability contract: the DISCONNECT the
		 * transport sends suppresses the will, so the shutdown reports
		 * `offline` itself. */
		publish_availability(NODERED_AVAILABILITY_OFFLINE);
		/* Give the transport its bounded flush window; see
		 * NODERED_OFFLINE_FLUSH_MS. */
		if (s_integration.connected) {
			(void)osal_task_delay_ms(NODERED_OFFLINE_FLUSH_MS);
		}
		/* The persistent subscription is consumer-owned state that survives
		 * mqtt_app_deinit() as well: it is removed before the session ends
		 * so a later session never inherits the command filter. */
		drop_command_subscription();
		/* The will is consumer-owned state that survives mqtt_app_deinit(),
		 * so it is cleared here: a later session must not inherit this
		 * availability topic, which would report a foreign device offline. */
		(void)mqtt_app_set_will(NULL);
		mqtt_app_deinit();
	}

	reset_state();
}

hq_integration_result_t hq_integration_publish_state(const char *state_json)
{
	hq_integration_result_t built;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (state_json == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!s_integration.connected || !mqtt_app_is_connected()) {
		s_integration.last_error = HQ_INTEGRATION_ERR_NOT_CONNECTED;
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	built = build_state_payload(state_json, s_integration.last_state,
				    sizeof(s_integration.last_state));
	if (built != HQ_INTEGRATION_OK) {
		s_integration.last_error = built;
		return built;
	}

	/* The document is the state of the device even when the publication
	 * failed: the reconnect that follows sends it again. */
	if (!publish_retained(s_integration.state_topic,
			      s_integration.last_state)) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.published_states++;
	s_integration.last_error = 0;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (handler == NULL) {
		s_integration.command_handler = NULL;
		s_integration.command_user_data = NULL;
		drop_command_subscription();
		s_integration.last_error = 0;
		return HQ_INTEGRATION_OK;
	}

	s_integration.command_handler = handler;
	s_integration.command_user_data = user_data;
	if (!ensure_command_subscription()) {
		/* The handler stays registered; the next connection event retries
		 * the subscription. */
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.last_error = 0;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json)
{
	(void)entity;
	(void)name;
	(void)data_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child)
{
	(void)child;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	(void)device_id;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_set_child_online(const char *device_id,
							bool online)
{
	(void)device_id;
	(void)online;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id,
				   const char *state_json)
{
	(void)device_id;
	(void)state_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json)
{
	(void)device_id;
	(void)entity;
	(void)name;
	(void)data_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_status(hq_integration_status_t *out_status)
{
	if (out_status == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	out_status->connection = HQ_INTEGRATION_CONNECTION_OFFLINE;
	out_status->initialized = false;
	out_status->command_handler_set = false;
	out_status->last_error = 0;
	out_status->published_states = 0u;
	out_status->received_commands = 0u;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_OK;
	}

	/* READY is the state a consumer waits for before it sends a command: the
	 * session is up and the device has said what it is (`meta`). */
	out_status->connection = (s_integration.meta_published &&
				  s_integration.connected) ?
					 HQ_INTEGRATION_CONNECTION_READY :
					 HQ_INTEGRATION_CONNECTION_CONNECTING;
	out_status->initialized = true;
	out_status->command_handler_set =
		s_integration.command_handler != NULL;
	out_status->last_error = s_integration.last_error;
	out_status->published_states = s_integration.published_states;
	out_status->received_commands = s_integration.received_commands;

	return HQ_INTEGRATION_OK;
}
