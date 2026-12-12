/**
 *******************************************************************************
 * @file    ha_integration.c
 * @brief   Home Assistant (MQTT discovery) implementation of hq_integration.h
 *
 * The adapter owns the single broker session of the image and exposes it
 * through the integration-neutral API:
 *
 *   - init            -> mqtt_config/mqtt_app start, discovery publication
 *                        (one document per entity of the platform entity set)
 *                        and the `online` availability message,
 *   - publish_state   -> the state document on hq/v1/<site>/<id>/state,
 *   - on_command      -> subscription of hq/v1/<site>/<id>/cmd/+,
 *   - status          -> READY once the transport is up and the discovery
 *                        documents have been published.
 *
 * The entity set
 * --------------
 * The state document the platform publishes (`hq_integration_publish_state()`)
 * is described once, in s_entities: the dimmable light, the uptime sensor and
 * the online binary sensor. Those are the entities Home Assistant is told about
 * during init(); the value templates read the members of the state document, so
 * a product that publishes the documented state document is fully described
 * without a line of discovery code.
 *
 * The light is the writable entity of the set and carries two commands,
 * `set_light` and `set_brightness` (see the comment above s_entities). Both are
 * delivered to the single handler registered with hq_integration_on_command()
 * with the same bounds and response semantics as every other command: the
 * payload as a JSON object, and the handler's answer published on
 * `hq/v1/<site>/<id>/cmd/<name>/res`.
 *
 * Nothing outside this component includes a ha_* header: the discovery wire
 * format lives in ha_discovery.h and is used here and by the unit tests only.
 *******************************************************************************
 */

#include "hq_integration.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "ha_discovery.h"
#include "mqtt_app.h"
#include "mqtt_config.h"
#include "osal_log.h"
#include "osal_task.h"

/* ------------------------------------------------------------------------- */
/* Bounds and defaults                                                       */
/* ------------------------------------------------------------------------- */

/** Longest command payload accepted from the broker (with NUL). */
#define HA_COMMAND_PAYLOAD_MAX_BYTES 512u

/** QoS of the discovery, state, availability and result publications. */
#define HA_PUBLISH_QOS 1

/** QoS of the command subscription. */
#define HA_SUBSCRIBE_QOS 1

/**
 * Timeout of the SUBSCRIBE/UNSUBSCRIBE handshake.
 *
 * The subscription is only ever established from the application context (see
 * update_command_subscription()): the MQTT event loop must not block waiting
 * for its own SUBACK, so the transport callback never subscribes.
 */
#define HA_SUBSCRIBE_TIMEOUT_MS 5000u

/** Availability messages of the device availability topic. */
#define HA_AVAILABILITY_ONLINE "online"
#define HA_AVAILABILITY_OFFLINE "offline"

/**
 * Time the transport gets to flush the `offline` availability message of the
 * clean shutdown before the session is stopped.
 *
 * The availability topic is reported at both ends of a session:
 *
 *   - an unclean loss (power cut, panic, RF loss without a FIN) is reported by
 *     the broker last will the integration registers before every connect
 *     (register_availability_will()), and
 *   - the orderly shutdown is reported by this explicit publication, because
 *     the MQTT DISCONNECT that ends the session suppresses the will.
 *
 * The clean message is queued, so the transport is given this bounded window
 * to put it on the wire; MQTT has no notion of "flush" beyond that.
 */
#define HA_OFFLINE_FLUSH_MS 100u

#define HA_DEFAULT_KEEPALIVE_SEC 60u
#define HA_DEFAULT_RECONNECT_INITIAL_DELAY_MS 30000u
#define HA_DEFAULT_RECONNECT_MAX_DELAY_MS 300000u

/**
 * Brightness scale the platform entity set advertises for the dimmable light
 * (`brightness_scale` of the discovery document), and therefore the range of
 * the `light.brightness` member of the state document.
 *
 * It is the platform contract value (HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX), so
 * the discovered range equals the documented one. The adapter does not enforce
 * it - the handler owns the lamp - and a product with a narrower range answers
 * with HQ_INTEGRATION_COMMAND_REJECTED, which Home Assistant shows as a failed
 * command and the next state publication corrects.
 */
#define HA_BRIGHTNESS_SCALE HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX

#define HA_TOPIC_STATE_MAX_LEN HA_DISCOVERY_TOPIC_MAX_LEN
#define HA_TOPIC_COMMAND_MAX_LEN HA_DISCOVERY_TOPIC_MAX_LEN

/* ------------------------------------------------------------------------- */
/* The platform entity set                                                   */
/* ------------------------------------------------------------------------- */

/*
 * The entities below describe the state document of the platform
 * (hq_integration.h, "The platform state document"):
 *
 *   {
 *     "light": { "on": true, "brightness": 42 },
 *     "uptime_ms": 1234,
 *     "state": "online"
 *   }
 *
 * Every value template reads one member of that document, so Home Assistant
 * receives the value without a second topic.
 *
 * `light` is a dimmable light in Home Assistant's *default* schema: the state
 * and the brightness are two templates over the same state document, and both
 * commands stay on the `cmd/<name>` namespace of the contract:
 *
 *   - set_light      hq/v1/<site>/<id>/cmd/set_light
 *                    Home Assistant's own "ON"/"OFF" payload, delivered to the
 *                    handler as {"payload": "ON"|"OFF"} (or as {"on": true} for
 *                    a client that publishes the object directly);
 *   - set_brightness hq/v1/<site>/<id>/cmd/set_brightness
 *                    {"brightness": 0..HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX},
 *                    templated from the 1..brightness_scale value Home
 *                    Assistant sends.
 *
 * The adapter does no brightness policy of its own: it forwards both payloads
 * to the registered handler and relays its answer, so the application owns the
 * lamp and its range (see HA_BRIGHTNESS_SCALE and the hq_integration.h
 * contract).
 */
static const ha_discovery_entity_t s_entities[] = {
	{
		.object_id = "light",
		.name = "Light",
		.component = HA_DISCOVERY_COMPONENT_LIGHT,
		.value_template =
			"{{ 'ON' if value_json.light.on else 'OFF' }}",
		.command = "set_light",
		.brightness_value_template =
			"{{ value_json.light.brightness }}",
		.brightness_command = "set_brightness",
		.brightness_command_template = "{\"brightness\": {{ value }}}",
		.brightness_scale = HA_BRIGHTNESS_SCALE,
	},
	{
		.object_id = "uptime",
		.name = "Uptime",
		.component = HA_DISCOVERY_COMPONENT_SENSOR,
		.value_template = "{{ value_json.uptime_ms }}",
		.unit_of_measurement = "ms",
		.state_class = "measurement",
	},
	{
		.object_id = "online",
		.name = "Online",
		.component = HA_DISCOVERY_COMPONENT_BINARY_SENSOR,
		.value_template =
			"{{ 'ON' if value_json.state == 'online' else "
			"'OFF' }}",
		.device_class = "connectivity",
	},
};

#define HA_ENTITY_COUNT (sizeof(s_entities) / sizeof(s_entities[0]))

/*
 * The RGB variant of the `light` entity (`hq_integration_config_t::rgb_light`).
 * It replaces s_entities[0] in the discovery bundle and adds Home Assistant's
 * `rgb_*` keys to the same entity, so the device is still ONE light:
 *
 *   - the colour is read from the same state document, `light.rgb`
 *     (`[red, green, blue]`, 0..HQ_INTEGRATION_LIGHT_COLOR_MAX), through a
 *     template that renders it as `<red>,<green>,<blue>`;
 *   - set_color      hq/v1/<site>/<id>/cmd/set_color
 *                    {"red": 0..255, "green": 0..255, "blue": 0..255},
 *                    templated from the `red`/`green`/`blue` variables Home
 *                    Assistant provides.
 *
 * Home Assistant sends a colour at FULL brightness and the brightness on its
 * own topic when both are configured, so `set_color` changes the colour only and
 * `set_brightness` the brightness only. The adapter forwards the payloads and
 * relays the handler's answer, exactly like the two other light commands.
 */
static const ha_discovery_entity_t s_light_rgb = {
	.object_id = "light",
	.name = "Light",
	.component = HA_DISCOVERY_COMPONENT_LIGHT,
	.value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
	.command = "set_light",
	.brightness_value_template = "{{ value_json.light.brightness }}",
	.brightness_command = "set_brightness",
	.brightness_command_template = "{\"brightness\": {{ value }}}",
	.brightness_scale = HA_BRIGHTNESS_SCALE,
	.rgb_value_template = "{{ value_json.light.rgb | join(',') }}",
	.rgb_command = "set_color",
	.rgb_command_template =
		"{\"red\": {{ red }}, \"green\": {{ green }}, \"blue\": {{ blue }}}",
};

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

typedef struct ha_integration_state {
	bool initialized;
	bool mqtt_started;
	bool connected;
	bool command_subscribed;
	bool discovery_published;
	/* Is the verified transport snapshot of this session applied by init()? */
	bool verified_applied;
	/* Does the light entity carry the RGB keys (config->rgb_light)? */
	bool rgb_light;
	hq_integration_command_fn_t command_handler;
	void *command_user_data;
	int32_t last_error;
	uint32_t published_states;
	uint32_t received_commands;
	char endpoint[HQ_INTEGRATION_ENDPOINT_MAX_LEN + 1u];
	char integration_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char credential[HQ_INTEGRATION_CREDENTIAL_MAX_LEN + 1u];
	char device_name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char site_id[HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	char ca_path[HQ_INTEGRATION_CERT_PATH_MAX_LEN + 1u];
	char client_cert_path[HQ_INTEGRATION_CERT_PATH_MAX_LEN + 1u];
	char client_key_path[HQ_INTEGRATION_CERT_PATH_MAX_LEN + 1u];
	char state_topic[HA_TOPIC_STATE_MAX_LEN];
	char availability_topic[HA_TOPIC_STATE_MAX_LEN];
	char command_filter[HA_TOPIC_COMMAND_MAX_LEN];
	/* Borrowed string pointers: they point into the buffers above. */
	ha_discovery_device_t discovery;
} ha_integration_state_t;

static ha_integration_state_t s_integration;

/* Transport callback of the command subscription. */
static void ha_integration_on_message(const char *topic, const char *message,
				      size_t message_len);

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
 * Rebind the borrowed pointers of the discovery description to the buffers of
 * the state structure. Called after every reset, so the description never
 * points at memory that has been overwritten.
 */
static void bind_discovery_description(void)
{
	s_integration.discovery.node_id = s_integration.integration_id;
	s_integration.discovery.device_name = s_integration.device_name;
	s_integration.discovery.site_id = s_integration.site_id;
}

/**
 * Is the endpoint a URI this integration can use?
 *
 * Home Assistant and Node-RED speak plain MQTT or MQTT over TLS; anything else
 * (an HTTPS ThingsBoard URL, a bare host name) is rejected during init instead
 * of failing silently in the transport.
 */
static bool endpoint_is_supported(const char *endpoint)
{
	return strncmp(endpoint, "mqtt://", strlen("mqtt://")) == 0 ||
	       strncmp(endpoint, "mqtts://", strlen("mqtts://")) == 0;
}

static bool endpoint_is_tls(const char *endpoint)
{
	return strncmp(endpoint, "mqtts://", strlen("mqtts://")) == 0;
}

/**
 * Does the configuration carry TLS material at all?
 *
 * A CA or a client identity is only meaningful to a TLS endpoint, and an
 * `mqtts://` endpoint is only usable with a CA (see the "Verified TLS
 * transport" contract in hq_integration.h), so both directions of the check
 * below exist to keep the two session kinds apart instead of guessing.
 */
static bool tls_material_given(const hq_integration_config_t *config)
{
	return !is_blank(config->ca_path) ||
	       !is_blank(config->client_cert_path) ||
	       !is_blank(config->client_key_path);
}

/**
 * Validate the endpoint/TLS matrix of the configuration.
 *
 * Runs before any state is touched, so a rejected combination never leaves a
 * half-configured transport behind.
 *
 * @return true when the combination is usable.
 */
static bool transport_config_is_valid(const hq_integration_config_t *config)
{
	if (!endpoint_is_tls(config->endpoint)) {
		/* A plaintext session cannot use a CA or an mTLS identity; a
		 * caller that passes one has a misconfiguration, not a no-op. */
		return !tls_material_given(config);
	}

	/* TLS without a trust anchor would be an unverified session. */
	if (is_blank(config->ca_path)) {
		osal_log_error("[ha] 'mqtts://' endpoint without a CA");
		return false;
	}

	/* The client identity is all-or-nothing. */
	if (is_blank(config->client_cert_path) !=
	    is_blank(config->client_key_path)) {
		osal_log_error("[ha] half-specified client identity");
		return false;
	}

	return true;
}

/**
 * Configure the broker session.
 *
 * A plaintext endpoint keeps the historical setter sequence. A TLS endpoint
 * goes through the verified apply, which is what makes the session verified
 * rather than merely encrypted: it turns TLS on, clears skip-verify, resolves
 * the CA and the optional client identity from the paths and registers the
 * configuration-owner validation callback, so every reconnect is re-validated
 * against this same snapshot instead of rereading the mutable config.
 *
 * @return The init result of the transport configuration.
 */
static hq_integration_result_t configure_transport(void)
{
	mqtt_verified_config_t verified;
	mqtt_verified_config_status_t status;

	if (!endpoint_is_tls(s_integration.endpoint)) {
		/* The adapter is not the verified owner of a plaintext session:
		 * close any snapshot/gate a previous verified apply (this adapter's
		 * or a product's) left behind, so a stale fail-closed gate cannot
		 * later block the session's own apply-config path. */
		mqtt_config_invalidate_verified();
		mqtt_config_init();
		mqtt_config_set_string(s_integration.endpoint,
				       MQTT_CONFIG_VALUE_ADDRESS);
		mqtt_config_set_string(s_integration.integration_id,
				       MQTT_CONFIG_VALUE_CLIENT_ID);
		mqtt_config_set_string(s_integration.integration_id,
				       MQTT_CONFIG_VALUE_USERNAME);
		mqtt_config_set_string(s_integration.credential,
				       MQTT_CONFIG_VALUE_PASSWORD);
		mqtt_config_set_bool(false, MQTT_CONFIG_VALUE_SSL);
		return HQ_INTEGRATION_OK;
	}

	memset(&verified, 0, sizeof(verified));
	verified.address = s_integration.endpoint;
	verified.client_id = s_integration.integration_id;
	verified.username = s_integration.integration_id;
	verified.password = s_integration.credential;
	verified.ca_path = s_integration.ca_path;
	verified.client_cert_path = is_blank(s_integration.client_cert_path) ?
					    NULL :
					    s_integration.client_cert_path;
	verified.client_key_path = is_blank(s_integration.client_key_path) ?
					   NULL :
					   s_integration.client_key_path;

	status = mqtt_config_apply_verified(&verified);
	if (status == MQTT_VERIFIED_CONFIG_OK) {
		s_integration.verified_applied = true;
		return HQ_INTEGRATION_OK;
	}

	/* A rejected snapshot is a configuration error (bad path, unreadable
	 * material); a failure after the values were accepted is the transport
	 * refusing the apply. Neither leaves a verified session behind. */
	osal_log_error("[ha] verified transport apply rejected (status=%d)",
		       (int)status);
	if (status == MQTT_VERIFIED_CONFIG_APPLY_ERROR) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
}

/* ------------------------------------------------------------------------- */
/* Discovery and availability                                                */
/* ------------------------------------------------------------------------- */

/**
 * Publish the discovery document of every entity of the platform entity set.
 *
 * A document Home Assistant cannot consume (an entity whose description does
 * not fit the MQTT message limit, for example) is logged and skipped: one
 * broken entity must not prevent the device from reporting its state.
 *
 * @return true when every document was handed to the transport.
 */
static bool publish_discovery(void)
{
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	bool all_published = true;

	for (size_t index = 0; index < HA_ENTITY_COUNT; index++) {
		const ha_discovery_entity_t *entity = &s_entities[index];

		/* The RGB light replaces the dimmable one (entity 0). When its
		 * larger document does not fit the message limit (a very long
		 * device identity), the dimmable document is published instead:
		 * the device stays usable and keeps the colour command, only
		 * Home Assistant offers no colour picker. */
		if (index == 0u && s_integration.rgb_light) {
			if (ha_discovery_payload(&s_integration.discovery,
						 &s_light_rgb, payload,
						 sizeof(payload)) ==
			    HA_DISCOVERY_OK) {
				entity = &s_light_rgb;
			} else {
				osal_log_warning(
					"[ha] RGB light document does not fit; "
					"publishing the dimmable light");
			}
		}

		if (ha_discovery_config_topic(&s_integration.discovery, entity,
					      topic, sizeof(topic)) !=
			    HA_DISCOVERY_OK ||
		    ha_discovery_payload(&s_integration.discovery, entity,
					 payload,
					 sizeof(payload)) != HA_DISCOVERY_OK) {
			osal_log_warning(
				"[ha] discovery document of '%s' not built",
				entity->object_id);
			all_published = false;
			continue;
		}

		if (!mqtt_app_post_data(topic, payload, HA_PUBLISH_QOS)) {
			osal_log_warning(
				"[ha] discovery publication of '%s' failed",
				entity->object_id);
			all_published = false;
			continue;
		}

		osal_log_info("[ha] discovery %s -> %s", topic, payload);
	}

	return all_published;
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

	if (!mqtt_app_post_data(s_integration.availability_topic, message,
				HA_PUBLISH_QOS)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
	}
}

/**
 * Register the broker last will of the device availability topic.
 *
 * The will is a CONNECT property, so it is registered before the transport
 * starts the session; the platform keeps the registration across connects, so
 * every reconnect of this device carries it. It is the unclean half of the
 * availability contract: the broker publishes `offline` (retained, at the QoS of
 * every other availability publication) when the session ends without an MQTT
 * DISCONNECT, which a power cut, a panic or an RF loss never sends.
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
	will.payload = HA_AVAILABILITY_OFFLINE;
	will.qos = HA_PUBLISH_QOS;
	will.retain = true;

	if (!mqtt_app_set_will(&will)) {
		osal_log_warning("[ha] availability last will rejected");
		return false;
	}

	osal_log_info("[ha] availability last will %s -> %s", will.topic,
		      will.payload);
	return true;
}

/* ------------------------------------------------------------------------- */
/* Command subscription                                                      */
/* ------------------------------------------------------------------------- */

/**
 * Subscribe to the command filter when a handler is registered and the
 * transport is usable. Called from init(), on_command() and publish_state(),
 * so a handler registered before the transport came up is picked up as soon as
 * the application touches the integration again.
 *
 * The MQTT transport hands its connect event over on the event loop, and
 * mqtt_app_subscribe() waits for the SUBACK of that same loop, so this function
 * is never called from the transport callback: a reconnected session marks the
 * subscription as dropped and the next application call re-establishes it.
 */
static void update_command_subscription(void)
{
	if (!s_integration.initialized || !s_integration.connected) {
		return;
	}

	if (s_integration.command_handler == NULL) {
		if (s_integration.command_subscribed) {
			(void)mqtt_app_unsubscribe(s_integration.command_filter,
						   HA_SUBSCRIBE_TIMEOUT_MS);
			s_integration.command_subscribed = false;
		}
		return;
	}

	if (s_integration.command_subscribed ||
	    s_integration.command_filter[0] == '\0') {
		return;
	}

	if (mqtt_app_subscribe(s_integration.command_filter, HA_SUBSCRIBE_QOS,
			       ha_integration_on_message,
			       HA_SUBSCRIBE_TIMEOUT_MS)) {
		s_integration.command_subscribed = true;
	} else {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		osal_log_warning("[ha] command subscription failed");
	}
}

/**
 * Copy the command payload into a NUL-terminated buffer.
 *
 * The transport hands over a length-delimited payload that is not NUL
 * terminated, so it is copied (and bounded) before it is parsed.
 *
 * @return false when the payload does not fit @p buffer.
 */
static bool copy_payload(const char *message, size_t message_len, char *buffer,
			 size_t buffer_size)
{
	if (message == NULL) {
		(void)snprintf(buffer, buffer_size, "{}");
		return true;
	}
	if (message_len >= buffer_size) {
		return false;
	}

	memcpy(buffer, message, message_len);
	buffer[message_len] = '\0';
	return true;
}

/**
 * Normalize the payload of a command into a JSON object.
 *
 * The contract of hq_integration_command_t promises a JSON object. Home
 * Assistant publishes whatever the entity command template produced, which is
 * a JSON object for the platform entity set - `{"brightness": 42}` for
 * `set_brightness`, and either its own raw `ON`/`OFF` on the `set_light`
 * command topic or a `{"on": true}` object from a client that publishes the
 * document directly. A payload that is not an object is therefore delivered
 * wrapped as {"payload": <raw string>}, which is how the light switch's
 * `ON`/`OFF` reaches the handler.
 *
 * @return The JSON document to hand to the handler; @p owned is set to true
 *         when the caller must release it with cJSON_free().
 */
static const char *normalize_payload(const char *raw, char **owned)
{
	cJSON *parsed;
	const char *cursor;

	*owned = NULL;

	/* An empty command carries the empty JSON object of the contract. */
	for (cursor = raw; *cursor == ' ' || *cursor == '\t' ||
			   *cursor == '\r' || *cursor == '\n';
	     cursor++) {
	}
	if (*cursor == '\0') {
		return "{}";
	}

	parsed = cJSON_Parse(raw);
	if (cJSON_IsObject(parsed)) {
		cJSON_Delete(parsed);
		return raw;
	}
	cJSON_Delete(parsed);

	cJSON *wrapper = cJSON_CreateObject();
	if (wrapper == NULL) {
		return "{}";
	}
	if (cJSON_AddStringToObject(wrapper, "payload", raw) == NULL) {
		cJSON_Delete(wrapper);
		return "{}";
	}

	*owned = cJSON_PrintUnformatted(wrapper);
	cJSON_Delete(wrapper);
	return *owned != NULL ? *owned : "{}";
}

/**
 * Transport message callback of the command subscription.
 *
 * Runs in the MQTT event loop: it extracts the command name from
 * `hq/v1/<site>/<id>/cmd/<name>`, hands the command to the registered handler
 * and publishes the response on `hq/v1/<site>/<id>/cmd/<name>/res`.
 */
static void ha_integration_on_message(const char *topic, const char *message,
				      size_t message_len)
{
	char payload[HA_COMMAND_PAYLOAD_MAX_BYTES];
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	char result_topic[HA_TOPIC_COMMAND_MAX_LEN];
	hq_integration_command_t command;
	hq_integration_command_result_t result;
	const char *command_name;
	const char *command_payload;
	const char *response_payload;
	char *owned = NULL;
	size_t prefix_length;
	size_t name_length;

	if (s_integration.command_handler == NULL || topic == NULL) {
		return;
	}

	/* The subscription filter already restricts the topic to
	 * hq/v1/<site>/<id>/cmd/+, but the callback is the only place that
	 * knows the exact prefix, so the name is derived from it. */
	prefix_length = strlen(s_integration.command_filter);
	if (prefix_length < 2u || strlen(topic) < prefix_length ||
	    strncmp(topic, s_integration.command_filter, prefix_length - 1u) !=
		    0) {
		return;
	}

	/* The filter ends with the single-level wildcard the topic replaced. */
	command_name = topic + (prefix_length - 1u);
	name_length = strlen(command_name);
	if (name_length == 0u ||
	    name_length > HQ_INTEGRATION_COMMAND_NAME_MAX_LEN) {
		osal_log_warning("[ha] command name rejected (len=%u)",
				 (unsigned)name_length);
		return;
	}

	if (!copy_payload(message, message_len, payload, sizeof(payload))) {
		osal_log_warning("[ha] command payload of '%s' too large",
				 command_name);
		return;
	}

	command_payload = normalize_payload(payload, &owned);
	memset(response, 0, sizeof(response));
	command.name = command_name;
	command.payload_json = command_payload;
	command.request_id = 0;

	s_integration.received_commands++;
	result = s_integration.command_handler(&command, response,
					       sizeof(response),
					       s_integration.command_user_data);
	cJSON_free(owned);

	if (result == HQ_INTEGRATION_COMMAND_UNHANDLED) {
		return;
	}

	if (response[0] != '\0') {
		response_payload = response;
	} else if (result == HQ_INTEGRATION_COMMAND_ACCEPTED) {
		response_payload = "{\"ok\":true}";
	} else {
		response_payload = "{\"ok\":false}";
	}

	if (ha_discovery_command_topic(&s_integration.discovery, command_name,
				       result_topic, sizeof(result_topic)) !=
	    HA_DISCOVERY_OK) {
		return;
	}
	if (strlen(result_topic) + strlen("/res") >= sizeof(result_topic)) {
		return;
	}
	strcat(result_topic, "/res");

	if (!mqtt_app_post_data(result_topic, response_payload,
				HA_PUBLISH_QOS)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
	}
}

/* ------------------------------------------------------------------------- */
/* Transport lifecycle                                                       */
/* ------------------------------------------------------------------------- */

static void ha_integration_on_connect(void)
{
	s_integration.connected = true;
	s_integration.command_subscribed = false;
	s_integration.last_error = 0;

	osal_log_info("[ha] connected to %s", s_integration.endpoint);

	s_integration.discovery_published = publish_discovery();
	if (!s_integration.discovery_published) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
	}
	publish_availability(HA_AVAILABILITY_ONLINE);
	/* The command subscription is (re)established from the application
	 * context; see update_command_subscription(). */
}

static void ha_integration_on_disconnect(mqtt_disconnect_reason_t reason)
{
	(void)reason;

	s_integration.connected = false;
	s_integration.command_subscribed = false;
	s_integration.discovery_published = false;
	osal_log_info("[ha] disconnected from %s", s_integration.endpoint);
}

static void
ha_integration_on_connect_failure(mqtt_connect_failure_reason_t reason)
{
	osal_log_warning("[ha] connection attempt failed (reason=%d)",
			 (int)reason);
	s_integration.connected = false;
	s_integration.discovery_published = false;
	s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
}

/* ------------------------------------------------------------------------- */
/* hq_integration.h implementation                                           */
/* ------------------------------------------------------------------------- */

hq_integration_result_t
hq_integration_init(const hq_integration_config_t *config)
{
	mqtt_connection_policy_t policy;
	hq_integration_result_t transport;

	if (config == NULL || is_blank(config->endpoint) ||
	    is_blank(config->integration_id)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (s_integration.initialized) {
		return HQ_INTEGRATION_ERR_ALREADY_INITIALIZED;
	}

	if (!endpoint_is_supported(config->endpoint)) {
		osal_log_error("[ha] unsupported endpoint '%s'",
			       config->endpoint);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!transport_config_is_valid(config)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	reset_state();
	bind_discovery_description();

	if (!copy_string(s_integration.endpoint, sizeof(s_integration.endpoint),
			 config->endpoint) ||
	    !copy_string(s_integration.integration_id,
			 sizeof(s_integration.integration_id),
			 config->integration_id) ||
	    !copy_string(s_integration.credential,
			 sizeof(s_integration.credential),
			 config->credential) ||
	    !copy_string(s_integration.device_name,
			 sizeof(s_integration.device_name),
			 is_blank(config->device_name) ?
				 config->integration_id :
				 config->device_name) ||
	    !copy_string(s_integration.site_id, sizeof(s_integration.site_id),
			 config->site_id) ||
	    !copy_string(s_integration.ca_path, sizeof(s_integration.ca_path),
			 config->ca_path) ||
	    !copy_string(s_integration.client_cert_path,
			 sizeof(s_integration.client_cert_path),
			 config->client_cert_path) ||
	    !copy_string(s_integration.client_key_path,
			 sizeof(s_integration.client_key_path),
			 config->client_key_path)) {
		reset_state();
		bind_discovery_description();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	s_integration.rgb_light = config->rgb_light;

	if (ha_discovery_state_topic(
		    &s_integration.discovery, s_integration.state_topic,
		    sizeof(s_integration.state_topic)) != HA_DISCOVERY_OK ||
	    ha_discovery_availability_topic(
		    &s_integration.discovery, s_integration.availability_topic,
		    sizeof(s_integration.availability_topic)) !=
		    HA_DISCOVERY_OK ||
	    ha_discovery_command_filter(
		    &s_integration.discovery, s_integration.command_filter,
		    sizeof(s_integration.command_filter)) != HA_DISCOVERY_OK) {
		osal_log_error("[ha] topic namespace of '%s' is not usable",
			       s_integration.integration_id);
		reset_state();
		bind_discovery_description();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* Broker session: the integration id is both the MQTT client id and the
	 * user name (hq_integration.h), the credential is the password. A TLS
	 * endpoint goes through the verified apply, which keeps verification on
	 * and registers the reconnect gate; see configure_transport(). */
	transport = configure_transport();
	if (transport != HQ_INTEGRATION_OK) {
		reset_state();
		bind_discovery_description();
		return transport;
	}

	memset(&policy, 0, sizeof(policy));
	policy.keepalive_sec = config->keepalive_sec != 0u ?
				       config->keepalive_sec :
				       HA_DEFAULT_KEEPALIVE_SEC;
	policy.reconnect_initial_delay_ms =
		HA_DEFAULT_RECONNECT_INITIAL_DELAY_MS;
	policy.reconnect_max_delay_ms = HA_DEFAULT_RECONNECT_MAX_DELAY_MS;
	policy.reconnect_exponential_backoff = false;
	mqtt_app_set_connection_policy(&policy);

	mqtt_app_set_connect_callback(ha_integration_on_connect);
	mqtt_app_set_disconnect_callback(ha_integration_on_disconnect);
	mqtt_app_set_connect_failure_callback(
		ha_integration_on_connect_failure);

	/* The availability will belongs to the session this init is about to
	 * start, so it is registered before mqtt_app_init() (a CONNECT property,
	 * see register_availability_will()). */
	s_integration.initialized = true;
	s_integration.last_error = 0;
	if (!register_availability_will()) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
	}

	/* The transport may report the connection synchronously (a mock or an
	 * already open session), so the state is initialized before the start. */
	mqtt_app_init();
	s_integration.mqtt_started = true;
	s_integration.connected = mqtt_app_is_connected();

	update_command_subscription();

	osal_log_info("[ha] initialized (id=%s, site=%s, endpoint=%s)",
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
		publish_availability(HA_AVAILABILITY_OFFLINE);
		/* Give the transport its bounded flush window; see
		 * HA_OFFLINE_FLUSH_MS. */
		if (s_integration.connected) {
			(void)osal_task_delay_ms(HA_OFFLINE_FLUSH_MS);
		}
		/* The will is consumer-owned state that survives mqtt_app_deinit(),
		 * so it is cleared here: a later session (another image, or a second
		 * consumer of the same client) must not inherit this availability
		 * topic, which would report a foreign device offline. */
		(void)mqtt_app_set_will(NULL);
		mqtt_app_deinit();
	}

	/* The verified snapshot (and its reconnect gate) is the transport state
	 * this session installed, so it is released with the session: a later
	 * init() applies its own configuration instead of inheriting a snapshot
	 * of a device that is no longer running. */
	if (s_integration.verified_applied) {
		mqtt_config_invalidate_verified();
	}

	reset_state();
	bind_discovery_description();
}

hq_integration_result_t hq_integration_publish_state(const char *state_json)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (state_json == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	update_command_subscription();

	if (!s_integration.connected || !mqtt_app_is_connected()) {
		s_integration.last_error = HQ_INTEGRATION_ERR_NOT_CONNECTED;
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	if (!mqtt_app_post_data(s_integration.state_topic, state_json,
				HA_PUBLISH_QOS)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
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

	s_integration.command_handler = handler;
	s_integration.command_user_data = handler != NULL ? user_data : NULL;
	update_command_subscription();

	if (handler != NULL && !s_integration.command_subscribed &&
	    s_integration.connected) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.last_error = 0;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_status(hq_integration_status_t *out_status)
{
	if (out_status == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	memset(out_status, 0, sizeof(*out_status));
	out_status->initialized = s_integration.initialized;
	out_status->command_handler_set = s_integration.command_handler != NULL;
	out_status->last_error = s_integration.last_error;
	out_status->published_states = s_integration.published_states;
	out_status->received_commands = s_integration.received_commands;

	if (!s_integration.initialized || !s_integration.connected) {
		out_status->connection =
			s_integration.initialized ?
				HQ_INTEGRATION_CONNECTION_CONNECTING :
				HQ_INTEGRATION_CONNECTION_OFFLINE;
	} else if (s_integration.discovery_published) {
		out_status->connection = HQ_INTEGRATION_CONNECTION_READY;
	} else {
		out_status->connection = HQ_INTEGRATION_CONNECTION_CONNECTING;
	}

	return HQ_INTEGRATION_OK;
}
