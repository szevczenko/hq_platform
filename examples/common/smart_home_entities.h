/**
 * @file smart_home_entities.h
 * @brief Entity sets of the smart-home reference products.
 *
 * The platform fixes no entity set (hq_integration.h); a product describes its
 * own. The smart-home examples describe a lamp: a dimmable or RGB light, an
 * uptime sensor and an online binary sensor, over this state document:
 *
 *     {
 *       "light": { "on": true, "brightness": 42, "rgb": [255, 0, 0] },
 *       "uptime_ms": 1234,
 *       "state": "online"
 *     }
 *
 * The commands are `set_light`, `set_brightness` and (RGB only) `set_color`.
 * The wire format Home Assistant sees is pinned by the integration tests.
 */

#ifndef SMART_HOME_ENTITIES_H
#define SMART_HOME_ENTITIES_H

#include "hq_integration.h"

/** Brightness scale of the lamp: 0..SMART_HOME_BRIGHTNESS_MAX. */
#define SMART_HOME_BRIGHTNESS_MAX 100
/** Upper bound of a colour channel. */
#define SMART_HOME_COLOR_MAX 255

#define SMART_HOME_ENTITY_COUNT 3u

/* Dimmable lamp: the descriptors differ only in the colour members. */
#define SMART_HOME_UPTIME_ENTITY                                              \
	{                                                                      \
		.id = "uptime", .name = "Uptime",                              \
		.kind = HQ_INTEGRATION_ENTITY_SENSOR,                          \
		.state_path = "uptime_ms", .unit = "ms",                       \
		.state_class = "measurement",                                  \
	}

#define SMART_HOME_ONLINE_ENTITY                                              \
	{                                                                      \
		.id = "online", .name = "Online",                              \
		.kind = HQ_INTEGRATION_ENTITY_BINARY_SENSOR,                   \
		.state_path = "state", .on_value = "online",                   \
		.device_class = "connectivity",                                \
	}

static const hq_integration_entity_t smart_home_entities[SMART_HOME_ENTITY_COUNT] = {
	{
		.id = "light",
		.name = "Light",
		.kind = HQ_INTEGRATION_ENTITY_LIGHT,
		.state_path = "light.on",
		.command = "set_light",
		.level_path = "light.brightness",
		.level_command = "set_brightness",
		.level_max = SMART_HOME_BRIGHTNESS_MAX,
	},
	SMART_HOME_UPTIME_ENTITY,
	SMART_HOME_ONLINE_ENTITY,
};

/** The same lamp with a colour output (`light.rgb`, `set_color`). */
static const hq_integration_entity_t smart_home_entities_rgb[SMART_HOME_ENTITY_COUNT] = {
	{
		.id = "light",
		.name = "Light",
		.kind = HQ_INTEGRATION_ENTITY_LIGHT,
		.state_path = "light.on",
		.command = "set_light",
		.level_path = "light.brightness",
		.level_command = "set_brightness",
		.level_max = SMART_HOME_BRIGHTNESS_MAX,
		.color_path = "light.rgb",
		.color_command = "set_color",
	},
	SMART_HOME_UPTIME_ENTITY,
	SMART_HOME_ONLINE_ENTITY,
};

#endif /* SMART_HOME_ENTITIES_H */
