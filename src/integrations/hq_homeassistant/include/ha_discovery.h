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
 * Example (the `light` entity of the platform smart-home state document):
 *
 * @code
 * static const ha_discovery_entity_t light = {
 *     .object_id = "light",
 *     .name = "Light",
 *     .component = HA_DISCOVERY_COMPONENT_LIGHT,
 *     .value_template = "{{ 'ON' if value_json.light.on else 'OFF' }}",
 *     .command = "set_light",
 *     .brightness_value_template = "{{ value_json.light.brightness }}",
 *     .brightness_command = "set_brightness",
 *     .brightness_command_template = "{\"brightness\": {{ value }}}",
 *     .brightness_scale = 100,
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
 *       publishes the discovery documents of the entity set the product
 *       passes in hq_integration_config_t (see ha_integration.c). The header
 *       exists for products that describe their own entity set and for the
 *       unit tests of the wire format.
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
 * The MQTT client rejects a message at or above `MQTT_APP_MESSAGE_MAX_LEN`
 * (1536 by default, CONFIG_MQTT_APP_MESSAGE_MAX_LEN in
 * src/connectivity/hq_mqtt/Kconfig), so a discovery document that does not fit
 * this buffer could not be published either; the builder reports
 * #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL instead of truncating a document Home
 * Assistant would reject. The two bounds are documented together: a profile may
 * only lower the message bound below this one if it publishes no document near
 * this size.
 *
 * The bound is the worst case of the entity set, not of a single document: a
 * dimmable `light` (the default schema of Home Assistant, see
 * ha_discovery_entity_t) carries more topics and templates than a switch, and
 * every topic repeats the device id. Measured with the contract-maximum
 * @c node_id, @c device_name and @c site_id (64 characters each) and the key
 * shape the platform adapter emits, the document is 1396 bytes including the
 * NUL, so it fits both this buffer and the MQTT message limit. A description
 * that adds every optional light key at those maximum identities is larger; the
 * builder then reports #HA_DISCOVERY_ERR_BUFFER_TOO_SMALL rather than emitting
 * a truncated document Home Assistant would reject. Both pinned numbers are
 * asserted by test_payload_fits_the_transport_limit() in
 * tests/hq_homeassistant/ha_discovery_test.c, so this comment cannot drift from
 * the builder.
 */
#define HA_DISCOVERY_PAYLOAD_MAX_BYTES 1536u

/**
 * Bounds of a non-zero ha_discovery_entity_t::brightness_scale.
 *
 * Home Assistant requires `brightness_scale >= 1`; 0 in the description means
 * "use Home Assistant's default (255)" and is left out of the document.
 */
#define HA_DISCOVERY_BRIGHTNESS_SCALE_MIN 1
#define HA_DISCOVERY_BRIGHTNESS_SCALE_MAX 65535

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
 * carries a command topic plus payload/state on/off values, a `sensor` carries
 * none of them, and a `light` (the Home Assistant *default* schema) carries a
 * command topic plus the optional brightness pair.
 */
typedef enum ha_discovery_component {
	HA_DISCOVERY_COMPONENT_BINARY_SENSOR = 0,
	HA_DISCOVERY_COMPONENT_SENSOR,
	HA_DISCOVERY_COMPONENT_SWITCH,
	/**
	 * A dimmable light in Home Assistant's *default* schema: the state and
	 * the brightness are read from the same state document with templates,
	 * and every command stays on `hq/v1/<site>/<id>/cmd/<name>`.
	 */
	HA_DISCOVERY_COMPONENT_LIGHT
} ha_discovery_component_t;

/**
 * @brief One Home Assistant entity of a device.
 *
 * Required fields are @c object_id, @c name, @c component and
 * @c value_template; every other field is optional and left out of the
 * document when it is NULL or empty. A @c switch and a @c light also require
 * @c command (the command name of `hq/v1/<site>/<id>/cmd/<name>`).
 *
 * The light fields (#HA_DISCOVERY_COMPONENT_LIGHT):
 *
 *   - @c value_template becomes the light's `state_value_template` (the
 *     documented key name of that component) and reads the on/off member of
 *     the state document;
 *   - @c brightness_value_template plus @c brightness_command describe the
 *     brightness: a home assistant light whose command topic has no state
 *     topic is silently optimistic (the UI would show a brightness the device
 *     never confirmed), so the builder rejects one half of the pair without
 *     the other;
 *   - @c brightness_scale bounds the device brightness range (0 means "use
 *     Home Assistant's default 255");
 *   - @c on_command_type selects when Home Assistant sends the on/off command
 *     relative to the brightness command;
 *   - @c rgb_value_template plus @c rgb_command describe an RGB colour (Home
 *     Assistant's `rgb_*` keys): the template must render the state as
 *     `<red>,<green>,<blue>` (0..255 each) and the command carries the colour
 *     through @c rgb_command_template, whose variables are `red`, `green` and
 *     `blue`. The pair is all-or-nothing for the same reason as the brightness
 *     pair, and is independent of it: a light with both pairs keeps colour and
 *     brightness as two separate commands (Home Assistant then sends the colour
 *     at full brightness and the brightness on its own topic).
 *
 * A light without the brightness pair is a valid on/off light and carries no
 * brightness key at all; a light without the RGB pair carries no colour key.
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
	 * `{{ value_json.light.on }}`. Emitted as `value_template`, and as
	 * `state_value_template` for a light (its documented key name).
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
	/**
	 * Light only: template that extracts the brightness from the same state
	 * document the @c value_template reads, for example
	 * `{{ value_json.light.brightness }}`. Required together with
	 * @c brightness_command.
	 */
	const char *brightness_value_template;
	/**
	 * Light only: command name of the brightness, the `<name>` of
	 * `hq/v1/<site>/<id>/cmd/<name>`. Required together with
	 * @c brightness_value_template.
	 */
	const char *brightness_command;
	/**
	 * Light only: template that turns the brightness Home Assistant sends
	 * into the JSON command payload of the platform, for example
	 * `{"brightness": {{ value }}}`. Omitted when NULL.
	 */
	const char *brightness_command_template;
	/**
	 * Light only: when Home Assistant sends the on/off command relative to
	 * the brightness command - "first", "last" or "brightness". Omitted when
	 * NULL or when it is Home Assistant's own default ("last").
	 */
	const char *on_command_type;
	/**
	 * Light only: upper bound of the device brightness range
	 * (#HA_DISCOVERY_BRIGHTNESS_SCALE_MIN..#HA_DISCOVERY_BRIGHTNESS_SCALE_MAX).
	 * 0 selects Home Assistant's default (255) and is left out of the
	 * document; any other value outside the bounds is rejected.
	 */
	int brightness_scale;
	/**
	 * Light only: template that extracts the colour from the same state
	 * document, rendered as `<red>,<green>,<blue>`, for example
	 * `{{ value_json.light.rgb | join(',') }}`. Required together with
	 * @c rgb_command.
	 */
	const char *rgb_value_template;
	/**
	 * Light only: command name of the colour, the `<name>` of
	 * `hq/v1/<site>/<id>/cmd/<name>`. Required together with
	 * @c rgb_value_template.
	 */
	const char *rgb_command;
	/**
	 * Light only: template that turns the colour Home Assistant sends (the
	 * variables `red`, `green` and `blue`, 0..255) into the JSON command
	 * payload of the platform, for example
	 * `{"red": {{ red }}, "green": {{ green }}, "blue": {{ blue }}}`.
	 * Omitted when NULL.
	 */
	const char *rgb_command_template;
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
	/** Device this one is reached through (a gateway's node id), written as
	 *  `via_device`; optional. */
	const char *via_device;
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
 * document stays inside one MQTT message of the platform client
 * (#HA_DISCOVERY_PAYLOAD_MAX_BYTES): `payload_available`/
 * `payload_not_available` are the "online"/"offline" of the availability
 * topic, `payload_on`/`payload_off` (plus the switch `state_on`/`state_off`)
 * default to "ON"/"OFF", and the light `on_command_type` defaults to "last"
 * and its `brightness_scale` to 255. A description that overrides one of
 * those values carries the key.
 *
 * A `light` keeps the per-entity contract of the other components: its
 * `state_topic` and `state_value_template` read the same state document, its
 * `brightness_state_topic` is that same topic, and both of its commands stay
 * on `hq/v1/<site>/<id>/cmd/<name>`. The builder rejects a light that
 * specifies only one of @c brightness_value_template and
 * @c brightness_command (or only one of @c rgb_value_template and
 * @c rgb_command): Home Assistant would otherwise switch that attribute to
 * optimistic mode and show a value the device never confirmed.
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
