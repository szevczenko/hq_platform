/**
 *******************************************************************************
 * @file    ha_discovery.h
 * @brief   Home Assistant MQTT discovery documents (integrations layer)
 *
 * Home Assistant learns a device from *discovery* messages: one JSON document
 * per entity on
 *
 *     homeassistant/<component>/<node_id>/<object_id>/config
 *
 * which tells Home Assistant where the entity publishes its state
 * (`state_topic`), how to extract the value from that payload
 * (`value_template`), how the device is identified (`device`) and whether it is
 * reachable (`availability_topic`).
 *
 * This header is the pure-logic part of the hq_homeassistant component: it maps
 * a device description and an entity description onto the discovery topic and
 * payload of the platform MQTT contract (contracts/mqtt.asyncapi.yaml):
 *
 *     state          hq/v1/<site_id>/<device_id>/state          (retained)
 *     availability   hq/v1/<site_id>/<device_id>/availability   (retained)
 *     command        hq/v1/<site_id>/<device_id>/cmd/<name>
 *     command result hq/v1/<site_id>/<device_id>/cmd/<name>/res
 *
 * The module builds strings only: it opens no connection and needs no OSAL, no
 * task and no configuration, so the exact wire format is unit-tested on the
 * host (tests/hq_homeassistant/ha_discovery_test.c) in every profile, no
 * matter which integration the profile selects.
 *
 * Example (the `light` switch of the platform smart-home state document):
 *
 * @code
 * static const ha_discovery_entity_t light = {
 *     .object_id = "light",
 *     .name = "Light",
 *     .component = HA_DISCOVERY_COMPONENT_SWITCH,
 *     .value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
 *     .command = "set_light",
 *     .payload_on = "ON",
 *     .payload_off = "OFF",
 * };
 *
 * ha_discovery_device_t device = { .node_id = "lamp01", .device_name = "Lamp" };
 * char topic[HA_DISCOVERY_TOPIC_MAX_LEN];
 * char payload[HA_DISCOVERY_PAYLOAD_MAX_BYTES];
 *
 * ha_discovery_config_topic(&device, &light, topic, sizeof(topic));
 * ha_discovery_payload(&device, &light, payload, sizeof(payload));
 * @endcode
 *
 * @note Application code that only publishes state and receives commands needs
 *       none of this: it includes hq_integration.h, and the integration
 *       publishes the discovery documents of the platform entity set itself
 *       (see ha_integration.c). The header exists for products that describe
 *       their own entity set and for the unit tests of the wire format.
 *******************************************************************************
 */

#ifndef HA_DISCOVERY_H
#define HA_DISCOVERY_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Bounds                                                                    */
/* ------------------------------------------------------------------------- */

/** Discovery prefix every Home Assistant installation listens on. */
#define HA_DISCOVERY_PREFIX "homeassistant"

/** Maximum length (with NUL) of one discovery/state/command topic. */
#define HA_DISCOVERY_TOPIC_MAX_LEN 256u

/**
 * Maximum size (with NUL) of one discovery payload.
 *
 * The MQTT client accepts a 512-byte message (MQTT_APP_MESSAGE_MAX_LEN), so a
 * discovery document that does not fit this buffer could not be published
 * either; the builder reports #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL instead of
 * truncating a document Home Assistant would reject.
 */
#define HA_DISCOVERY_PAYLOAD_MAX_BYTES 512u

/* ------------------------------------------------------------------------- */
/* Result codes                                                              */
/* ------------------------------------------------------------------------- */

/**
 * @brief Result of a discovery builder call.
 */
typedef enum ha_discovery_result {
	/** The document/topic was written completely. */
	HA_DISCOVERY_OK = 0,
	/**
	 * A required field is NULL/empty or contains a character the topic or
	 * the document cannot carry (a '/' or a wildcard in an id).
	 */
	HA_DISCOVERY_ERR_INVALID_ARGUMENT = -1,
	/** The output buffer is too small for the complete document/topic. */
	HA_DISCOVERY_ERR_BUFFER_TOO_SMALL = -2,
	/** The JSON document could not be built (out of memory). */
	HA_DISCOVERY_ERR_NO_MEMORY = -3
} ha_discovery_result_t;

/* ------------------------------------------------------------------------- */
/* Descriptions                                                              */
/* ------------------------------------------------------------------------- */

/**
 * @brief Home Assistant component (the entity domain) of a discovery message.
 *
 * The component selects the discovery topic segment and the entity-specific
 * payload keys: a `binary_sensor` carries payload_on/payload_off, a `switch`
 * carries a command topic plus payload/state on/off values, and a `sensor`
 * carries none of them.
 */
typedef enum ha_discovery_component {
	HA_DISCOVERY_COMPONENT_BINARY_SENSOR = 0,
	HA_DISCOVERY_COMPONENT_SENSOR,
	HA_DISCOVERY_COMPONENT_SWITCH
} ha_discovery_component_t;

/**
 * @brief One Home Assistant entity of a device.
 *
 * Required fields are @c object_id, @c name, @c component and
 * @c value_template; every other field is optional and left out of the
 * document when it is NULL or empty. A @c switch also requires @c command
 * (the command name of `hq/v1/<site>/<id>/cmd/<name>`).
 */
typedef struct ha_discovery_entity {
	/**
	 * Object id of the entity: the last discovery topic segment and the
	 * suffix of the `unique_id`. Must not contain '/' or a wildcard.
	 */
	const char *object_id;
	/** Friendly name shown by Home Assistant. */
	const char *name;
	/** Home Assistant component (entity domain). */
	ha_discovery_component_t component;
	/**
	 * Jinja template that extracts the value from the state document
	 * published on the state topic, for example
	 * `{{ value_json.light.on }}`.
	 */
	const char *value_template;
	/** Unit of measurement of a numeric sensor, for example "ms". */
	const char *unit_of_measurement;
	/** Home Assistant device class, for example "temperature". */
	const char *device_class;
	/** Home Assistant state class, for example "measurement". */
	const char *state_class;
	/**
	 * Command name of a writable entity: the `<name>` of
	 * `hq/v1/<site>/<id>/cmd/<name>`. NULL for a read-only entity.
	 */
	const char *command;
	/**
	 * Jinja template that turns the payload_on/payload_off value Home
	 * Assistant sends into the JSON command payload of the platform, for
	 * example `{"on": {{ 'true' if value == 'ON' else 'false' }}}`.
	 */
	const char *command_template;
	/** Payload Home Assistant sends for "on"; omitted when NULL. */
	const char *payload_on;
	/** Payload Home Assistant sends for "off"; omitted when NULL. */
	const char *payload_off;
	/** State value of "on"; omitted when NULL (switch only). */
	const char *state_on;
	/** State value of "off"; omitted when NULL (switch only). */
	const char *state_off;
} ha_discovery_entity_t;

/**
 * @brief The device a discovery document belongs to.
 *
 * Required fields are @c node_id and @c device_name. @c site_id defaults to
 * "default", @c manufacturer to "hq_platform" and @c model to
 * "hq_homeassistant"; @c sw_version is omitted when it is NULL or empty.
 */
typedef struct ha_discovery_device {
	/**
	 * Integration/device id: discovery node id and `<device_id>` topic
	 * part. Must not contain '/' or a wildcard.
	 */
	const char *node_id;
	/** Human-readable device name shown by Home Assistant. */
	const char *device_name;
	/** Site namespace of the topic contract; NULL/empty selects "default". */
	const char *site_id;
	/** Manufacturer reported in the device block; NULL selects the default. */
	const char *manufacturer;
	/** Model reported in the device block; NULL selects the default. */
	const char *model;
	/** Firmware version reported in the device block; optional. */
	const char *sw_version;
} ha_discovery_device_t;

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

/**
 * @brief Topic name of a Home Assistant component, e.g. "binary_sensor".
 *
 * @param[in] component Component of the entity.
 *
 * @return The topic segment, or NULL for an unknown component.
 */
const char *ha_discovery_component_name(ha_discovery_component_t component);

/**
 * @brief Build the state topic `hq/v1/<site>/<id>/state`.
 *
 * @param[in]  device   Device description; @c node_id is required.
 * @param[out] out      Destination buffer (NUL-terminated on success).
 * @param[in]  out_size Size of @p out in bytes.
 *
 * @return #HA_DISCOVERY_OK, #HA_DISCOVERY_ERR_INVALID_ARGUMENT or
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL.
 */
ha_discovery_result_t
ha_discovery_state_topic(const ha_discovery_device_t *device, char *out,
			 size_t out_size);

/**
 * @brief Build the availability topic `hq/v1/<site>/<id>/availability`.
 *
 * @param[in]  device   Device description; @c node_id is required.
 * @param[out] out      Destination buffer (NUL-terminated on success).
 * @param[in]  out_size Size of @p out in bytes.
 *
 * @return #HA_DISCOVERY_OK, #HA_DISCOVERY_ERR_INVALID_ARGUMENT or
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL.
 */
ha_discovery_result_t
ha_discovery_availability_topic(const ha_discovery_device_t *device, char *out,
				size_t out_size);

/**
 * @brief Build the command topic `hq/v1/<site>/<id>/cmd/<command>`.
 *
 * @param[in]  device   Device description; @c node_id is required.
 * @param[in]  command  Command name; must not contain '/' or a wildcard.
 * @param[out] out      Destination buffer (NUL-terminated on success).
 * @param[in]  out_size Size of @p out in bytes.
 *
 * @return #HA_DISCOVERY_OK, #HA_DISCOVERY_ERR_INVALID_ARGUMENT or
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL.
 */
ha_discovery_result_t
ha_discovery_command_topic(const ha_discovery_device_t *device,
			   const char *command, char *out, size_t out_size);

/**
 * @brief Build the subscription filter of every command of the device:
 *        `hq/v1/<site>/<id>/cmd/+`.
 *
 * @param[in]  device   Device description; @c node_id is required.
 * @param[out] out      Destination buffer (NUL-terminated on success).
 * @param[in]  out_size Size of @p out in bytes.
 *
 * @return #HA_DISCOVERY_OK, #HA_DISCOVERY_ERR_INVALID_ARGUMENT or
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL.
 */
ha_discovery_result_t
ha_discovery_command_filter(const ha_discovery_device_t *device, char *out,
			    size_t out_size);

/**
 * @brief Build the discovery topic of one entity:
 *        `homeassistant/<component>/<node_id>/<object_id>/config`.
 *
 * @param[in]  device   Device description; @c node_id is required.
 * @param[in]  entity   Entity description; @c object_id and @c component are
 *                      required.
 * @param[out] out      Destination buffer (NUL-terminated on success).
 * @param[in]  out_size Size of @p out in bytes.
 *
 * @return #HA_DISCOVERY_OK, #HA_DISCOVERY_ERR_INVALID_ARGUMENT or
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL.
 */
ha_discovery_result_t
ha_discovery_config_topic(const ha_discovery_device_t *device,
			  const ha_discovery_entity_t *entity, char *out,
			  size_t out_size);

/**
 * @brief Build the discovery payload of one entity.
 *
 * The document carries the entity name, `unique_id` (`<node_id>_<object_id>`),
 * the state topic, the value template, the availability topic and the
 * component-specific keys, followed by the `device` block (identifiers, name,
 * manufacturer, model and, when supplied, the software version).
 *
 * Keys whose value is Home Assistant's own default are left out, so the whole
 * document stays inside one MQTT message of the platform client (512 bytes):
 * `payload_available`/`payload_not_available` are the "online"/"offline" of the
 * availability topic, and `payload_on`/`payload_off` (plus the switch
 * `state_on`/`state_off`) default to "ON"/"OFF". A description that overrides
 * one of those values carries the key.
 *
 * @param[in]  device   Device description; @c node_id and @c device_name are
 *                      required.
 * @param[in]  entity   Entity description; see ha_discovery_entity_t.
 * @param[out] out      Destination buffer (NUL-terminated on success).
 * @param[in]  out_size Size of @p out in bytes.
 *
 * @return #HA_DISCOVERY_OK, #HA_DISCOVERY_ERR_INVALID_ARGUMENT,
 *         #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL or #HA_DISCOVERY_ERR_NO_MEMORY.
 */
ha_discovery_result_t ha_discovery_payload(const ha_discovery_device_t *device,
					   const ha_discovery_entity_t *entity,
					   char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* HA_DISCOVERY_H */
