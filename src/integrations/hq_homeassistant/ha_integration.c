/**
 *******************************************************************************
 * @file    ha_integration.c
 * @brief   Home Assistant (MQTT discovery) implementation of hq_integration.h
 *
 * The adapter owns the single broker session of the image and exposes it
 * through the integration-neutral API:
 *
 *   - init            -> mqtt_config/mqtt_app start, discovery publication
 *                        (one document per entity of the product's entity set)
 *                        and the `online` availability message,
 *   - publish_state   -> the state document on hq/v1/<site>/<id>/state,
 *   - on_command      -> subscription of hq/v1/<site>/<id>/cmd/+,
 *   - status          -> READY once the transport is up and the discovery
 *                        documents have been published.
 *
 * The entity set
 * --------------
 * The application passes its entities (hq_integration_config_t::entities)
 * to init(). Each descriptor is mapped to one discovery document: the paths
 * become value templates over the state document, the commands become
 * `hq/v1/<site>/<id>/cmd/<name>` topics. A product that publishes a state
 * document with the members its descriptors name is fully described without a
 * line of discovery code. The platform itself fixes no entity set.
 *
 * A light carries up to three commands (on/off, level, colour). They are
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

#define HA_TOPIC_STATE_MAX_LEN HA_DISCOVERY_TOPIC_MAX_LEN
#define HA_TOPIC_COMMAND_MAX_LEN HA_DISCOVERY_TOPIC_MAX_LEN

/* ------------------------------------------------------------------------- */
/* Entities: descriptor -> discovery description                             */
/* ------------------------------------------------------------------------- */

/* Templates are built from the dotted paths; these bounds follow from
 * HQ_INTEGRATION_PATH_MAX_LEN and the fixed text around the path. */
#define HA_TEMPLATE_VALUE_MAX 160u
#define HA_TEMPLATE_SHORT_MAX 112u
#define HA_ON_VALUE_MAX_LEN 32u

static bool is_blank(const char *value);

typedef struct ha_entity_slot {
	ha_discovery_entity_t description;
	/* Descriptor of the colour-less variant used when the full document
	 * does not fit the message limit. */
	bool has_colour;
	char value_template[HA_TEMPLATE_VALUE_MAX];
	char level_template[HA_TEMPLATE_SHORT_MAX];
	char colour_template[HA_TEMPLATE_SHORT_MAX];
} ha_entity_slot_t;

static bool name_is_valid(const char *value, size_t max_len)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}
	length = strlen(value);
	if (length > max_len) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		char c = value[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_')) {
			return false;
		}
	}
	return true;
}

static bool child_id_is_valid(const char *value)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}
	length = strlen(value);
	if (length > HQ_INTEGRATION_ID_MAX_LEN) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		char c = value[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-')) {
			return false;
		}
	}
	return true;
}

/* Home Assistant reads `value_json.<name>` as the attribute first, so a member
 * named like a dict method would render the method, not the value. */
static bool segment_is_valid(const char *segment, size_t length)
{
	static const char *const dict_methods[] = {
		"clear",   "copy",       "fromkeys", "get",
		"items",   "keys",       "pop",      "popitem",
		"setdefault", "update",  "values",
	};
	bool digit_first = segment[0] >= '0' && segment[0] <= '9';

	for (size_t i = 0; i < sizeof(dict_methods) / sizeof(dict_methods[0]);
	     i++) {
		if (strlen(dict_methods[i]) == length &&
		    strncmp(segment, dict_methods[i], length) == 0) {
			return false;
		}
	}
	/* A segment starting with a digit is an index only when all digits. */
	if (digit_first) {
		for (size_t i = 0; i < length; i++) {
			if (segment[i] < '0' || segment[i] > '9') {
				return false;
			}
		}
	}
	return true;
}

static bool path_is_valid(const char *value)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}
	length = strlen(value);
	if (length > HQ_INTEGRATION_PATH_MAX_LEN || value[0] == '.' ||
	    value[length - 1u] == '.') {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		char c = value[i];
		bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			    (c >= '0' && c <= '9') || c == '_';

		if (c == '.') {
			if (value[i + 1u] == '.') {
				return false;
			}
		} else if (!word) {
			return false;
		}
	}
	for (const char *segment = value;;) {
		const char *dot = strchr(segment, '.');
		size_t len = dot != NULL ? (size_t)(dot - segment) :
					   strlen(segment);

		if (!segment_is_valid(segment, len)) {
			return false;
		}
		if (dot == NULL) {
			break;
		}
		segment = dot + 1;
	}
	return true;
}

/* The on value sits inside a Jinja string literal: no quote, backslash or
 * control character. */
static bool on_value_is_valid(const char *value)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}
	length = strlen(value);
	if (length > HA_ON_VALUE_MAX_LEN) {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		unsigned char c = (unsigned char)value[i];

		if (c < 0x20u || c == '\'' || c == '"' || c == '\\' ||
		    c == '{' || c == '}') {
			return false;
		}
	}
	return true;
}

static bool template_fits(int written, size_t capacity)
{
	return written > 0 && (size_t)written < capacity;
}

/**
 * Validate one descriptor and build its discovery description. The strings
 * of the descriptor are borrowed (they must outlive the session); only the
 * templates are built into the slot.
 */
static bool build_slot(ha_entity_slot_t *slot,
		       const hq_integration_entity_t *entity)
{
	ha_discovery_entity_t *d = &slot->description;
	bool has_level;
	bool has_colour;

	memset(slot, 0, sizeof(*slot));
	if (!name_is_valid(entity->id, HQ_INTEGRATION_ENTITY_ID_MAX_LEN) ||
	    is_blank(entity->name) || !path_is_valid(entity->state_path)) {
		return false;
	}
	d->object_id = entity->id;
	d->name = entity->name;
	d->unit_of_measurement = is_blank(entity->unit) ? NULL :
								entity->unit;
	d->device_class = is_blank(entity->device_class) ?
				  NULL :
				  entity->device_class;
	d->state_class = is_blank(entity->state_class) ?
				 NULL :
				 entity->state_class;

	switch (entity->kind) {
	case HQ_INTEGRATION_ENTITY_SENSOR:
		d->component = HA_DISCOVERY_COMPONENT_SENSOR;
		d->value_template = slot->value_template;
		return template_fits(snprintf(slot->value_template,
					      sizeof(slot->value_template),
					      "{{ value_json.%s }}",
					      entity->state_path),
				     sizeof(slot->value_template));

	case HQ_INTEGRATION_ENTITY_BINARY_SENSOR:
		d->component = HA_DISCOVERY_COMPONENT_BINARY_SENSOR;
		if (!on_value_is_valid(entity->on_value)) {
			return false;
		}
		d->value_template = slot->value_template;
		return template_fits(snprintf(slot->value_template,
					      sizeof(slot->value_template),
					      "{{ 'ON' if value_json.%s == "
					      "'%s' else 'OFF' }}",
					      entity->state_path,
					      entity->on_value),
				     sizeof(slot->value_template));

	case HQ_INTEGRATION_ENTITY_LIGHT:
		break;
	default:
		return false;
	}

	/* Light: on/off, optional level, optional colour. */
	d->component = HA_DISCOVERY_COMPONENT_LIGHT;
	d->unit_of_measurement = NULL;
	d->device_class = NULL;
	d->state_class = NULL;
	if (!name_is_valid(entity->command, HQ_INTEGRATION_COMMAND_NAME_MAX_LEN)) {
		return false;
	}
	d->command = entity->command;
	d->value_template = slot->value_template;
	if (!template_fits(snprintf(slot->value_template,
				    sizeof(slot->value_template),
				    "{{ 'ON' if value_json.%s else 'OFF' }}",
				    entity->state_path),
			   sizeof(slot->value_template))) {
		return false;
	}

	has_level = !is_blank(entity->level_path) ||
		    !is_blank(entity->level_command) ||
		    entity->level_max != 0;
	if (has_level) {
		if (!path_is_valid(entity->level_path) ||
		    !name_is_valid(entity->level_command,
				   HQ_INTEGRATION_COMMAND_NAME_MAX_LEN) ||
		    entity->level_max < HA_DISCOVERY_BRIGHTNESS_SCALE_MIN ||
		    entity->level_max > HA_DISCOVERY_BRIGHTNESS_SCALE_MAX ||
		    !template_fits(snprintf(slot->level_template,
					    sizeof(slot->level_template),
					    "{{ value_json.%s }}",
					    entity->level_path),
				   sizeof(slot->level_template))) {
			return false;
		}
		d->brightness_value_template = slot->level_template;
		d->brightness_command = entity->level_command;
		d->brightness_command_template = "{\"brightness\": {{ value }}}";
		d->brightness_scale = (int)entity->level_max;
	}

	has_colour = !is_blank(entity->color_path) ||
		     !is_blank(entity->color_command);
	if (has_colour) {
		if (!path_is_valid(entity->color_path) ||
		    !name_is_valid(entity->color_command,
				   HQ_INTEGRATION_COMMAND_NAME_MAX_LEN) ||
		    !template_fits(snprintf(slot->colour_template,
					    sizeof(slot->colour_template),
					    "{{ value_json.%s | join(',') }}",
					    entity->color_path),
				   sizeof(slot->colour_template))) {
			return false;
		}
		d->rgb_value_template = slot->colour_template;
		d->rgb_command = entity->color_command;
		d->rgb_command_template =
			"{\"red\": {{ red }}, \"green\": {{ green }}, "
			"\"blue\": {{ blue }}}";
		slot->has_colour = true;
	}
	return true;
}

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

/* A child device behind the gateway (ARCH-22). The entity array is the
 * product's; discovery documents are built from it on demand, so a child costs
 * no template buffers. */
typedef struct ha_child {
	bool used;
	bool online;
	bool subscribed;
	/* Announcement progress: the mqtt_app command queue holds only a few
	 * messages, so discovery and availability go out from the application
	 * thread (pump_children()) and resume where a full queue stopped them. */
	bool availability_due;
	size_t announce_next;
	char id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	const hq_integration_entity_t *entities;
	size_t entity_count;
} ha_child_t;

typedef struct ha_integration_state {
	bool initialized;
	bool mqtt_started;
	bool connected;
	bool command_subscribed;
	bool discovery_published;
	/* Is the verified transport snapshot of this session applied by init()? */
	bool verified_applied;
	size_t entity_count;
	ha_entity_slot_t entities[HQ_INTEGRATION_ENTITIES_MAX];
	hq_integration_command_fn_t command_handler;
	void *command_user_data;
	hq_integration_child_command_fn_t child_handler;
	void *child_user_data;
	ha_child_t children[HQ_INTEGRATION_CHILDREN_MAX];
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
 * Publish the discovery document of every entity of the device.
 *
 * A document Home Assistant cannot consume (an entity whose description does
 * not fit the MQTT message limit, for example) is logged and skipped: one
 * broken entity must not prevent the device from reporting its state.
 *
 * @return true when every document was handed to the transport.
 */
/* Publish the discovery document of one entity of @p device. */
static bool publish_entity_discovery(const ha_discovery_device_t *device,
				     const ha_entity_slot_t *slot)
{
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
	const ha_discovery_entity_t *entity = &slot->description;
	ha_discovery_entity_t plain;

	/* A light whose colour keys make the document too large for the message
	 * limit (a very long device identity) is published without them: the
	 * device stays usable and keeps the colour command, only Home Assistant
	 * offers no colour picker. */
	if (slot->has_colour &&
	    ha_discovery_payload(device, entity, payload, sizeof(payload)) !=
		    HA_DISCOVERY_OK) {
		plain = slot->description;
		plain.rgb_value_template = NULL;
		plain.rgb_command = NULL;
		plain.rgb_command_template = NULL;
		entity = &plain;
		osal_log_warning("[ha] colour light document does not fit; "
				 "publishing the light without colour keys");
	}

	if (ha_discovery_config_topic(device, entity, topic, sizeof(topic)) !=
		    HA_DISCOVERY_OK ||
	    ha_discovery_payload(device, entity, payload, sizeof(payload)) !=
		    HA_DISCOVERY_OK) {
		osal_log_warning("[ha] discovery document of '%s' not built",
				 entity->object_id);
		return false;
	}

	if (!mqtt_app_post_data(topic, payload, HA_PUBLISH_QOS)) {
		osal_log_warning("[ha] discovery publication of '%s' failed",
				 entity->object_id);
		return false;
	}

	osal_log_info("[ha] discovery %s -> %s", topic, payload);
	return true;
}

static void child_device(const ha_child_t *child, ha_discovery_device_t *out)
{
	memset(out, 0, sizeof(*out));
	out->node_id = child->id;
	out->device_name = child->name;
	out->site_id = s_integration.site_id;
	out->via_device = s_integration.integration_id;
}

static bool publish_child_availability(const ha_child_t *child)
{
	ha_discovery_device_t device;
	char topic[HA_TOPIC_STATE_MAX_LEN];

	if (!s_integration.connected) {
		return false;
	}
	child_device(child, &device);
	if (ha_discovery_availability_topic(&device, topic, sizeof(topic)) !=
		    HA_DISCOVERY_OK ||
	    !mqtt_app_post_data(topic,
				child->online ? HA_AVAILABILITY_ONLINE :
						HA_AVAILABILITY_OFFLINE,
				HA_PUBLISH_QOS)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		return false;
	}
	return true;
}

/* One scratch slot for the application-thread paths (pump, add, remove): a
 * slot is about 0.5 KB, which stays off the stack. Not used by the transport
 * callbacks. */
static ha_entity_slot_t s_scratch_slot;

/* Announce what is still due for every child; stops at the first message the
 * transport queue refuses and resumes on the next call. */
static void pump_children(void)
{
	if (!s_integration.initialized || !s_integration.connected) {
		return;
	}
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		ha_child_t *child = &s_integration.children[i];
		ha_discovery_device_t device;

		if (!child->used) {
			continue;
		}
		child_device(child, &device);
		while (child->announce_next < child->entity_count) {
			if (build_slot(&s_scratch_slot,
				       &child->entities[child->announce_next]) &&
			    !publish_entity_discovery(&device,
						      &s_scratch_slot)) {
				return;
			}
			child->announce_next++;
		}
		if (child->availability_due) {
			if (!publish_child_availability(child)) {
				return;
			}
			child->availability_due = false;
		}
	}
}

static bool publish_discovery(void)
{
	bool all_published = true;

	for (size_t index = 0; index < s_integration.entity_count; index++) {
		if (!publish_entity_discovery(&s_integration.discovery,
					      &s_integration.entities[index])) {
			all_published = false;
		}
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
static void update_child_subscriptions(void)
{
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		ha_child_t *child = &s_integration.children[i];
		ha_discovery_device_t device;
		char filter[HA_TOPIC_COMMAND_MAX_LEN];

		if (!child->used) {
			continue;
		}
		child_device(child, &device);
		if (ha_discovery_command_filter(&device, filter,
						sizeof(filter)) !=
		    HA_DISCOVERY_OK) {
			continue;
		}
		if (s_integration.child_handler == NULL) {
			if (child->subscribed) {
				(void)mqtt_app_unsubscribe(
					filter, HA_SUBSCRIBE_TIMEOUT_MS);
				child->subscribed = false;
			}
		} else if (!child->subscribed) {
			if (mqtt_app_subscribe(filter, HA_SUBSCRIBE_QOS,
					       ha_integration_on_message,
					       HA_SUBSCRIBE_TIMEOUT_MS)) {
				child->subscribed = true;
			} else {
				s_integration.last_error =
					HQ_INTEGRATION_ERR_TRANSPORT;
				osal_log_warning(
					"[ha] command subscription of '%s' failed",
					child->id);
			}
		}
	}
}

static void update_command_subscription(void)
{
	if (!s_integration.initialized || !s_integration.connected) {
		return;
	}

	pump_children();
	update_child_subscriptions();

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
 * a JSON object for the product's entity set - `{"brightness": 42}` for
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

/* Does @p topic match @p filter (`.../cmd/+`)? On success @p name points at
 * the command name inside @p topic. */
static bool match_command_topic(const char *filter, const char *topic,
				const char **name)
{
	size_t prefix_length = strlen(filter);

	if (prefix_length < 2u || strlen(topic) < prefix_length ||
	    strncmp(topic, filter, prefix_length - 1u) != 0) {
		return false;
	}
	/* The filter ends with the single-level wildcard the topic replaced. */
	*name = topic + (prefix_length - 1u);
	return true;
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
	ha_discovery_device_t device;
	const ha_child_t *child = NULL;
	size_t name_length;

	if (topic == NULL) {
		return;
	}

	/* The subscription filters restrict the topic to
	 * hq/v1/<site>/<id>/cmd/+ of the gateway or of one child, but the
	 * callback is the only place that knows the exact prefix, so the owner
	 * and the name are derived from it. */
	device = s_integration.discovery;
	if (!match_command_topic(s_integration.command_filter, topic,
				 &command_name)) {
		for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
			const ha_child_t *candidate = &s_integration.children[i];
			char filter[HA_TOPIC_COMMAND_MAX_LEN];

			if (!candidate->used) {
				continue;
			}
			child_device(candidate, &device);
			if (ha_discovery_command_filter(&device, filter,
							sizeof(filter)) ==
				    HA_DISCOVERY_OK &&
			    match_command_topic(filter, topic, &command_name)) {
				child = candidate;
				break;
			}
		}
		if (child == NULL) {
			return;
		}
	}
	if ((child == NULL && s_integration.command_handler == NULL) ||
	    (child != NULL && s_integration.child_handler == NULL)) {
		return;
	}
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
	command.defer_token = NULL;

	s_integration.received_commands++;
	if (child != NULL) {
		result = s_integration.child_handler(
			child->id, &command, response, sizeof(response),
			s_integration.child_user_data);
	} else {
		result = s_integration.command_handler(
			&command, response, sizeof(response),
			s_integration.command_user_data);
	}
	cJSON_free(owned);

	if (result == HQ_INTEGRATION_COMMAND_UNHANDLED ||
	    result == HQ_INTEGRATION_COMMAND_DEFERRED) {
		return;
	}

	if (response[0] != '\0') {
		response_payload = response;
	} else if (result == HQ_INTEGRATION_COMMAND_ACCEPTED) {
		response_payload = "{\"ok\":true}";
	} else {
		response_payload = "{\"ok\":false}";
	}

	if (ha_discovery_command_topic(&device, command_name, result_topic,
				       sizeof(result_topic)) !=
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
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		s_integration.children[i].subscribed = false;
		/* Announced again from the application thread. */
		s_integration.children[i].announce_next = 0;
		s_integration.children[i].availability_due = true;
	}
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
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		s_integration.children[i].subscribed = false;
	}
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

/**
 * Validate the entity descriptors of @p config and build their discovery
 * descriptions into the state. Duplicate ids and over-long sets are rejected.
 */
static bool same_command(const char *a, const char *b)
{
	return !is_blank(a) && !is_blank(b) && strcmp(a, b) == 0;
}

static bool entity_reuses_command(const hq_integration_entity_t *e)
{
	return same_command(e->command, e->level_command) ||
	       same_command(e->command, e->color_command) ||
	       same_command(e->level_command, e->color_command);
}

static bool commands_collide(const hq_integration_entity_t *a,
			     const hq_integration_entity_t *b)
{
	const char *ca[3] = { a->command, a->level_command, a->color_command };
	const char *cb[3] = { b->command, b->level_command, b->color_command };

	for (size_t i = 0; i < 3u; i++) {
		for (size_t j = 0; j < 3u; j++) {
			if (same_command(ca[i], cb[j])) {
				return true;
			}
		}
	}
	return false;
}

/* Entity @p index against the earlier ones: unique id, no shared command. */
static bool entity_conflicts_ok(const hq_integration_entity_t *entities,
				size_t index)
{
	for (size_t j = 0; j < index; j++) {
		if (strcmp(entities[j].id, entities[index].id) == 0) {
			osal_log_error("[ha] duplicate entity id '%s'",
				       entities[index].id);
			return false;
		}
		if (commands_collide(&entities[j], &entities[index])) {
			osal_log_error("[ha] entities '%s' and '%s' share a command",
				       entities[j].id, entities[index].id);
			return false;
		}
	}
	if (entity_reuses_command(&entities[index])) {
		osal_log_error("[ha] entity '%s' reuses a command",
			       entities[index].id);
		return false;
	}
	return true;
}

static bool load_entities(const hq_integration_config_t *config)
{
	if (config->entity_count > HQ_INTEGRATION_ENTITIES_MAX ||
	    (config->entity_count > 0u && config->entities == NULL)) {
		osal_log_error("[ha] invalid entity set (count %u)",
			       (unsigned)config->entity_count);
		return false;
	}
	for (size_t i = 0; i < config->entity_count; i++) {
		if (!build_slot(&s_integration.entities[i],
				&config->entities[i])) {
			osal_log_error("[ha] invalid entity descriptor #%u",
				       (unsigned)i);
			return false;
		}
		if (!entity_conflicts_ok(config->entities, i)) {
			return false;
		}
	}
	s_integration.entity_count = config->entity_count;
	return true;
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

	if (!load_entities(config)) {
		reset_state();
		bind_discovery_description();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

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
		for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
			if (s_integration.children[i].used) {
				s_integration.children[i].online = false;
				publish_child_availability(
					&s_integration.children[i]);
			}
		}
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

hq_integration_result_t hq_integration_publish_deferred_result(
	void *defer_token, hq_integration_command_result_t result,
	const char *response_json)
{
	(void)defer_token;
	(void)result;
	(void)response_json;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

/* ------------------------------------------------------------------------- */
/* Child devices (ARCH-22)                                                   */
/* ------------------------------------------------------------------------- */

static ha_child_t *find_child(const char *device_id)
{
	if (is_blank(device_id)) {
		return NULL;
	}
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		if (s_integration.children[i].used &&
		    strcmp(s_integration.children[i].id, device_id) == 0) {
			return &s_integration.children[i];
		}
	}
	return NULL;
}

/* Home Assistant's unique_id is "<device>_<entity>"; both parts may contain
 * '_', so two devices can produce the same one ("room"+"door_lock" and
 * "room_door"+"lock") and Home Assistant would drop the second entity. */
static bool unique_id_taken(const char *device, const char *entity)
{
	char wanted[2u * (HQ_INTEGRATION_ID_MAX_LEN + 1u)];
	char other[2u * (HQ_INTEGRATION_ID_MAX_LEN + 1u)];

	(void)snprintf(wanted, sizeof(wanted), "%s_%s", device, entity);
	for (size_t i = 0; i < s_integration.entity_count; i++) {
		(void)snprintf(other, sizeof(other), "%s_%s",
			       s_integration.integration_id,
			       s_integration.entities[i].description.object_id);
		if (strcmp(wanted, other) == 0) {
			return true;
		}
	}
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		const ha_child_t *c = &s_integration.children[i];

		if (!c->used) {
			continue;
		}
		for (size_t j = 0; j < c->entity_count; j++) {
			(void)snprintf(other, sizeof(other), "%s_%s", c->id,
				       c->entities[j].id);
			if (strcmp(wanted, other) == 0) {
				return true;
			}
		}
	}
	return false;
}

hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child)
{
	ha_child_t *slot = NULL;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (child == NULL || !child_id_is_valid(child->id) ||
	    strcmp(child->id, s_integration.integration_id) == 0 ||
	    is_blank(child->name) ||
	    strlen(child->name) > HQ_INTEGRATION_NAME_MAX_LEN ||
	    child->entity_count > HQ_INTEGRATION_ENTITIES_MAX ||
	    (child->entity_count > 0u && child->entities == NULL) ||
	    find_child(child->id) != NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	for (size_t i = 0; i < child->entity_count; i++) {
		if (!build_slot(&s_scratch_slot, &child->entities[i]) ||
		    !entity_conflicts_ok(child->entities, i) ||
		    unique_id_taken(child->id, child->entities[i].id)) {
			return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		}
	}
	for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
		if (!s_integration.children[i].used) {
			slot = &s_integration.children[i];
			break;
		}
	}
	if (slot == NULL) {
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}

	memset(slot, 0, sizeof(*slot));
	(void)copy_string(slot->id, sizeof(slot->id), child->id);
	(void)copy_string(slot->name, sizeof(slot->name), child->name);
	slot->entities = child->entities;
	slot->entity_count = child->entity_count;
	slot->availability_due = true;
	slot->used = true;

	/* Announced now when the session is up (a reconnect does it again); the
	 * child starts offline until the application says otherwise. */
	update_command_subscription(); /* announces and subscribes */
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	ha_child_t *child;
	ha_discovery_device_t device;
	char topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char filter[HA_TOPIC_COMMAND_MAX_LEN];

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	child = find_child(device_id);
	if (child == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	child_device(child, &device);
	if (s_integration.connected) {
		child->online = false;
		publish_child_availability(child);
		/* An empty configuration payload removes the entity from Home
		 * Assistant. */
		for (size_t i = 0; i < child->entity_count; i++) {
			if (build_slot(&s_scratch_slot, &child->entities[i]) &&
			    ha_discovery_config_topic(
				    &device, &s_scratch_slot.description, topic,
				    sizeof(topic)) ==
				    HA_DISCOVERY_OK) {
				(void)mqtt_app_post_data(topic, "",
							 HA_PUBLISH_QOS);
			}
		}
		/* Unsubscribe even when the flag says "not subscribed": a
		 * reconnect clears the flag while mqtt_app keeps the
		 * subscription and restores it. */
		if (ha_discovery_command_filter(&device, filter,
						sizeof(filter)) ==
			    HA_DISCOVERY_OK) {
			(void)mqtt_app_unsubscribe(filter,
						   HA_SUBSCRIBE_TIMEOUT_MS);
		}
	}
	memset(child, 0, sizeof(*child));
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_set_child_online(const char *device_id, bool online)
{
	ha_child_t *child;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	child = find_child(device_id);
	if (child == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	child->online = online;
	child->availability_due = true;
	pump_children();
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id, const char *state_json)
{
	ha_child_t *child;
	ha_discovery_device_t device;
	char topic[HA_TOPIC_STATE_MAX_LEN];

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	child = find_child(device_id);
	if (child == NULL || state_json == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	update_command_subscription();
	if (!s_integration.connected || !mqtt_app_is_connected()) {
		s_integration.last_error = HQ_INTEGRATION_ERR_NOT_CONNECTED;
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	child_device(child, &device);
	if (ha_discovery_state_topic(&device, topic, sizeof(topic)) !=
		    HA_DISCOVERY_OK ||
	    !mqtt_app_post_data(topic, state_json, HA_PUBLISH_QOS)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	s_integration.published_states++;
	s_integration.last_error = 0;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	s_integration.child_handler = handler;
	s_integration.child_user_data = handler != NULL ? user_data : NULL;
	update_command_subscription();
	if (handler != NULL && s_integration.connected) {
		for (size_t i = 0; i < HQ_INTEGRATION_CHILDREN_MAX; i++) {
			if (s_integration.children[i].used &&
			    !s_integration.children[i].subscribed) {
				return HQ_INTEGRATION_ERR_TRANSPORT;
			}
		}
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

/* Events, child events and the game-controller heartbeat belong to the hq/v1
 * Node-RED integration; Home Assistant has no channel for them. */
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
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	(void)handler;
	(void)user_data;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_off_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
					void *user_data)
{
	(void)handler;
	(void)user_data;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}
