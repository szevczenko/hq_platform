/**
 *******************************************************************************
 * @file    ha_discovery.c
 * @brief   Home Assistant MQTT discovery documents (integrations layer)
 *
 * Implementation of the pure-logic discovery builder declared in
 * ha_discovery.h: the topic layout of the platform MQTT contract and the
 * discovery JSON document of one entity.
 *
 * The document is assembled with cJSON so every value is escaped exactly once,
 * whatever the product puts into a device or entity name, and printed without
 * whitespace (the format Home Assistant parses and the broker stores).
 *******************************************************************************
 */

#include "ha_discovery.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"

/* ------------------------------------------------------------------------- */
/* Defaults of the device block                                              */
/* ------------------------------------------------------------------------- */

#define HA_DISCOVERY_DEFAULT_SITE "default"
#define HA_DISCOVERY_DEFAULT_MANUFACTURER "hq_platform"
#define HA_DISCOVERY_DEFAULT_MODEL "hq_homeassistant"

/* Payload values of a binary entity when the description does not override
 * them. Home Assistant defaults payload_on/payload_off to "ON"/"OFF" (and the
 * switch state_on/state_off to payload_on/payload_off), so an entity that uses
 * the canonical pair carries no such key at all: the discovery document stays
 * inside one MQTT message of the platform client.
 *
 * The availability messages are the Home Assistant defaults as well ("online" /
 * "offline", see payload_available/payload_not_available), which is exactly the
 * payload of the platform availability topic (contract `device_availability`),
 * so the document does not repeat them either. */

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool is_blank(const char *value)
{
	return value == NULL || value[0] == '\0';
}

/**
 * Is @p value usable as one topic level?
 *
 * A '/' would add a level to the topic (and silently change the address Home
 * Assistant subscribes to); '+' and '#' are MQTT wildcards, which a concrete
 * topic name must not contain. An empty value has no level at all.
 */
static bool is_topic_level(const char *value)
{
	if (is_blank(value)) {
		return false;
	}

	for (const char *cursor = value; *cursor != '\0'; cursor++) {
		if (*cursor == '/' || *cursor == '+' || *cursor == '#') {
			return false;
		}
	}

	return true;
}

static const char *site_or_default(const ha_discovery_device_t *device)
{
	return is_blank(device->site_id) ? HA_DISCOVERY_DEFAULT_SITE :
					   device->site_id;
}

/**
 * Format one topic into @p out.
 *
 * @return #HA_DISCOVERY_OK when the complete topic fits,
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL otherwise (a truncated topic is
 *         never written: it would address a different device).
 */
static ha_discovery_result_t write_topic(char *out, size_t out_size,
					 const char *format, ...)
{
	va_list arguments;
	int written;

	if (out == NULL || out_size == 0u) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	va_start(arguments, format);
	written = vsnprintf(out, out_size, format, arguments);
	va_end(arguments);

	if (written < 0) {
		out[0] = '\0';
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}
	if ((size_t)written >= out_size) {
		out[0] = '\0';
		return HA_DISCOVERY_ERR_BUFFER_TOO_SMALL;
	}

	return HA_DISCOVERY_OK;
}

/**
 * Validate the device fields every topic of the contract needs.
 */
static bool device_has_topic_identity(const ha_discovery_device_t *device)
{
	return device != NULL && is_topic_level(device->node_id) &&
	       is_topic_level(site_or_default(device));
}

static bool device_has_payload_identity(const ha_discovery_device_t *device)
{
	return device != NULL && is_topic_level(device->node_id) &&
	       is_topic_level(site_or_default(device)) &&
	       !is_blank(device->device_name);
}

/**
 * Add a string member unless the value is absent.
 *
 * An optional member that is NULL or empty is left out of the document
 * entirely: Home Assistant treats an empty `unit_of_measurement` differently
 * from a missing one.
 */
static void add_optional_string(cJSON *object, const char *key,
				const char *value)
{
	if (!is_blank(value)) {
		(void)cJSON_AddStringToObject(object, key, value);
	}
}

static cJSON *build_device_object(const ha_discovery_device_t *device)
{
	cJSON *object = cJSON_CreateObject();
	cJSON *identifiers;

	if (object == NULL) {
		return NULL;
	}

	identifiers = cJSON_AddArrayToObject(object, "identifiers");
	if (identifiers == NULL ||
	    cJSON_AddItemToArray(identifiers,
				 cJSON_CreateString(device->node_id)) == 0) {
		cJSON_Delete(object);
		return NULL;
	}

	(void)cJSON_AddStringToObject(object, "name", device->device_name);
	(void)cJSON_AddStringToObject(
		object, "manufacturer",
		is_blank(device->manufacturer) ?
			HA_DISCOVERY_DEFAULT_MANUFACTURER :
			device->manufacturer);
	(void)cJSON_AddStringToObject(object, "model",
				      is_blank(device->model) ?
					      HA_DISCOVERY_DEFAULT_MODEL :
					      device->model);
	add_optional_string(object, "sw_version", device->sw_version);
	add_optional_string(object, "via_device", device->via_device);

	return object;
}

/**
 * Is @p value one of the documented `on_command_type` values?
 */
static bool is_on_command_type(const char *value)
{
	return strcmp(value, "first") == 0 || strcmp(value, "last") == 0 ||
	       strcmp(value, "brightness") == 0;
}

/**
 * Add the keys of a Home Assistant `light` in its *default* schema.
 *
 * The state and the brightness are two templates over the one state document
 * the device publishes, and both commands stay in the `cmd/<name>` namespace
 * of the platform contract, so nothing about the transport changes.
 *
 * A light with a `brightness_command_topic` but no `brightness_state_topic`
 * would be optimistic in Home Assistant: the UI would show a brightness the
 * device never confirmed. The brightness pair is therefore all-or-nothing, and
 * so is the optional RGB pair (`rgb_state_topic` + `rgb_command_topic`), which
 * is independent of the brightness pair: Home Assistant then sends the colour
 * at full brightness and the brightness on its own topic.
 *
 * @return false when a required key is missing or a bound is violated.
 */
static bool add_light_keys(cJSON *root, const ha_discovery_device_t *device,
			   const ha_discovery_entity_t *entity)
{
	char command_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char brightness_command_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char rgb_command_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char state_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	bool has_brightness_value =
		!is_blank(entity->brightness_value_template);
	bool has_brightness_command = !is_blank(entity->brightness_command);
	bool has_rgb_value = !is_blank(entity->rgb_value_template);
	bool has_rgb_command = !is_blank(entity->rgb_command);

	if (!is_topic_level(entity->command)) {
		return false;
	}
	if (ha_discovery_command_topic(device, entity->command, command_topic,
				       sizeof(command_topic)) !=
	    HA_DISCOVERY_OK) {
		return false;
	}
	if (has_brightness_value != has_brightness_command ||
	    has_rgb_value != has_rgb_command) {
		return false;
	}
	if (has_brightness_command &&
	    (!is_topic_level(entity->brightness_command) ||
	     ha_discovery_command_topic(device, entity->brightness_command,
					brightness_command_topic,
					sizeof(brightness_command_topic)) !=
		     HA_DISCOVERY_OK)) {
		return false;
	}
	if (has_rgb_command &&
	    (!is_topic_level(entity->rgb_command) ||
	     ha_discovery_command_topic(device, entity->rgb_command,
					rgb_command_topic,
					sizeof(rgb_command_topic)) !=
		     HA_DISCOVERY_OK)) {
		return false;
	}
	if (entity->brightness_scale != 0 &&
	    (entity->brightness_scale < HA_DISCOVERY_BRIGHTNESS_SCALE_MIN ||
	     entity->brightness_scale > HA_DISCOVERY_BRIGHTNESS_SCALE_MAX)) {
		return false;
	}
	if (!is_blank(entity->on_command_type) &&
	    !is_on_command_type(entity->on_command_type)) {
		return false;
	}

	(void)cJSON_AddStringToObject(root, "command_topic", command_topic);
	add_optional_string(root, "command_template", entity->command_template);
	add_optional_string(root, "payload_on", entity->payload_on);
	add_optional_string(root, "payload_off", entity->payload_off);

	if (!has_brightness_command && !has_rgb_command) {
		return true;
	}

	if (ha_discovery_state_topic(device, state_topic,
				     sizeof(state_topic)) != HA_DISCOVERY_OK) {
		return false;
	}

	if (has_brightness_command) {
		(void)cJSON_AddStringToObject(root, "brightness_state_topic",
					      state_topic);
		(void)cJSON_AddStringToObject(root, "brightness_value_template",
					      entity->brightness_value_template);
		(void)cJSON_AddStringToObject(root, "brightness_command_topic",
					      brightness_command_topic);
		add_optional_string(root, "brightness_command_template",
				    entity->brightness_command_template);

		/* "last" is the Home Assistant default for on_command_type and
		 * 255 for brightness_scale, so the canonical values stay out of
		 * the document. */
		if (!is_blank(entity->on_command_type) &&
		    strcmp(entity->on_command_type, "last") != 0) {
			(void)cJSON_AddStringToObject(root, "on_command_type",
						      entity->on_command_type);
		}
		if (entity->brightness_scale != 0) {
			(void)cJSON_AddNumberToObject(
				root, "brightness_scale",
				(double)entity->brightness_scale);
		}
	}

	if (has_rgb_command) {
		(void)cJSON_AddStringToObject(root, "rgb_state_topic",
					      state_topic);
		(void)cJSON_AddStringToObject(root, "rgb_value_template",
					      entity->rgb_value_template);
		(void)cJSON_AddStringToObject(root, "rgb_command_topic",
					      rgb_command_topic);
		add_optional_string(root, "rgb_command_template",
				    entity->rgb_command_template);
	}

	return true;
}

/**
 * Add the keys that depend on the Home Assistant component.
 *
 * @return false when a required key of the component is missing.
 */
static bool add_component_keys(cJSON *root, const ha_discovery_device_t *device,
			       const ha_discovery_entity_t *entity)
{
	switch (entity->component) {
	case HA_DISCOVERY_COMPONENT_BINARY_SENSOR:
		/* The canonical ON/OFF pair is Home Assistant's own default; only
		 * an overriding description carries the keys. */
		add_optional_string(root, "payload_on", entity->payload_on);
		add_optional_string(root, "payload_off", entity->payload_off);
		return true;

	case HA_DISCOVERY_COMPONENT_SENSOR:
		add_optional_string(root, "unit_of_measurement",
				    entity->unit_of_measurement);
		add_optional_string(root, "device_class", entity->device_class);
		add_optional_string(root, "state_class", entity->state_class);
		return true;

	case HA_DISCOVERY_COMPONENT_SWITCH: {
		char command_topic[HA_DISCOVERY_TOPIC_MAX_LEN];

		if (!is_topic_level(entity->command)) {
			return false;
		}
		if (ha_discovery_command_topic(
			    device, entity->command, command_topic,
			    sizeof(command_topic)) != HA_DISCOVERY_OK) {
			return false;
		}

		(void)cJSON_AddStringToObject(root, "command_topic",
					      command_topic);
		add_optional_string(root, "command_template",
				    entity->command_template);
		add_optional_string(root, "payload_on", entity->payload_on);
		add_optional_string(root, "payload_off", entity->payload_off);
		add_optional_string(root, "state_on", entity->state_on);
		add_optional_string(root, "state_off", entity->state_off);
		return true;
	}

	case HA_DISCOVERY_COMPONENT_LIGHT:
		return add_light_keys(root, device, entity);

	default:
		return false;
	}
}

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

const char *ha_discovery_component_name(ha_discovery_component_t component)
{
	switch (component) {
	case HA_DISCOVERY_COMPONENT_BINARY_SENSOR:
		return "binary_sensor";
	case HA_DISCOVERY_COMPONENT_SENSOR:
		return "sensor";
	case HA_DISCOVERY_COMPONENT_SWITCH:
		return "switch";
	case HA_DISCOVERY_COMPONENT_LIGHT:
		return "light";
	default:
		return NULL;
	}
}

ha_discovery_result_t
ha_discovery_state_topic(const ha_discovery_device_t *device, char *out,
			 size_t out_size)
{
	if (!device_has_topic_identity(device)) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	return write_topic(out, out_size, "hq/v1/%s/%s/state",
			   site_or_default(device), device->node_id);
}

ha_discovery_result_t
ha_discovery_availability_topic(const ha_discovery_device_t *device, char *out,
				size_t out_size)
{
	if (!device_has_topic_identity(device)) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	return write_topic(out, out_size, "hq/v1/%s/%s/availability",
			   site_or_default(device), device->node_id);
}

ha_discovery_result_t
ha_discovery_command_topic(const ha_discovery_device_t *device,
			   const char *command, char *out, size_t out_size)
{
	if (!device_has_topic_identity(device) || !is_topic_level(command)) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	return write_topic(out, out_size, "hq/v1/%s/%s/cmd/%s",
			   site_or_default(device), device->node_id, command);
}

ha_discovery_result_t
ha_discovery_command_filter(const ha_discovery_device_t *device, char *out,
			    size_t out_size)
{
	if (!device_has_topic_identity(device)) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	return write_topic(out, out_size, "hq/v1/%s/%s/cmd/+",
			   site_or_default(device), device->node_id);
}

ha_discovery_result_t
ha_discovery_config_topic(const ha_discovery_device_t *device,
			  const ha_discovery_entity_t *entity, char *out,
			  size_t out_size)
{
	const char *component;

	if (!device_has_topic_identity(device) || entity == NULL ||
	    !is_topic_level(entity->object_id)) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	component = ha_discovery_component_name(entity->component);
	if (component == NULL) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	return write_topic(out, out_size, "%s/%s/%s/%s/config",
			   HA_DISCOVERY_PREFIX, component, device->node_id,
			   entity->object_id);
}

ha_discovery_result_t ha_discovery_payload(const ha_discovery_device_t *device,
					   const ha_discovery_entity_t *entity,
					   char *out, size_t out_size)
{
	char state_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char availability_topic[HA_DISCOVERY_TOPIC_MAX_LEN];
	char unique_id[HA_DISCOVERY_TOPIC_MAX_LEN];
	cJSON *root;
	cJSON *device_object;
	char *printed;
	size_t length;
	ha_discovery_result_t result = HA_DISCOVERY_OK;

	if (out == NULL || out_size == 0u ||
	    !device_has_payload_identity(device) || entity == NULL ||
	    !is_topic_level(entity->object_id) || is_blank(entity->name) ||
	    is_blank(entity->value_template) ||
	    ha_discovery_component_name(entity->component) == NULL) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	if (ha_discovery_state_topic(device, state_topic,
				     sizeof(state_topic)) != HA_DISCOVERY_OK ||
	    ha_discovery_availability_topic(device, availability_topic,
					    sizeof(availability_topic)) !=
		    HA_DISCOVERY_OK) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	if (snprintf(unique_id, sizeof(unique_id), "%s_%s", device->node_id,
		     entity->object_id) >= (int)sizeof(unique_id)) {
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	root = cJSON_CreateObject();
	if (root == NULL) {
		return HA_DISCOVERY_ERR_NO_MEMORY;
	}

	(void)cJSON_AddStringToObject(root, "name", entity->name);
	(void)cJSON_AddStringToObject(root, "unique_id", unique_id);
	(void)cJSON_AddStringToObject(root, "state_topic", state_topic);
	/* A light reads the state through state_value_template, the key name
	 * Home Assistant documents for that component; the other components use
	 * value_template. */
	(void)cJSON_AddStringToObject(
		root,
		entity->component == HA_DISCOVERY_COMPONENT_LIGHT ?
			"state_value_template" :
			"value_template",
		entity->value_template);
	(void)cJSON_AddStringToObject(root, "availability_topic",
				      availability_topic);

	if (!add_component_keys(root, device, entity)) {
		cJSON_Delete(root);
		return HA_DISCOVERY_ERR_INVALID_ARGUMENT;
	}

	device_object = build_device_object(device);
	if (device_object == NULL) {
		cJSON_Delete(root);
		return HA_DISCOVERY_ERR_NO_MEMORY;
	}
	if (cJSON_AddItemToObject(root, "device", device_object) == 0) {
		cJSON_Delete(device_object);
		cJSON_Delete(root);
		return HA_DISCOVERY_ERR_NO_MEMORY;
	}

	printed = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (printed == NULL) {
		return HA_DISCOVERY_ERR_NO_MEMORY;
	}

	length = strlen(printed);
	if (length >= out_size) {
		result = HA_DISCOVERY_ERR_BUFFER_TOO_SMALL;
		out[0] = '\0';
	} else {
		memcpy(out, printed, length + 1u);
	}

	cJSON_free(printed);
	return result;
}
