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
 * Commands, events, the game-controller heartbeat and child devices belong to
 * the following work packages of this component: the calls that need them
 * answer #HQ_INTEGRATION_ERR_UNSUPPORTED.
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

/** Length of one topic of the device namespace (`hq/v1/<site>/<id>/...`). */
#define NODERED_TOPIC_MAX_LEN 160u

/** Room the envelope members around the caller's document take at most. */
#define NODERED_ENVELOPE_OVERHEAD_BYTES 128u

#ifndef CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#define CONFIG_MQTT_APP_MESSAGE_MAX_LEN 1536
#endif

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
	/**
	 * The state document of the last publish_state(), published again on
	 * every connect so a consumer that missed it rebuilds its view.
	 */
	char last_state[NODERED_STATE_PAYLOAD_MAX_BYTES];
} nodered_integration_state_t;

static nodered_integration_state_t s_integration;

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
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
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
	out_status->last_error = s_integration.last_error;
	out_status->published_states = s_integration.published_states;
	out_status->received_commands = s_integration.received_commands;

	return HQ_INTEGRATION_OK;
}
