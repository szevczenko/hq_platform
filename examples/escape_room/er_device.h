#ifndef ER_DEVICE_H
#define ER_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hal_gpio.h"
#include "hq_entity.h"
#include "hq_entity_mqtt.h"
#include "hq_liveness.h"
#include "hq_level_input.h"
#include "hq_output.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER_DEVICE_MAX_CHANNELS HQ_ENTITY_MAX_HANDLERS

/** One contract entity and its simulated or physical HAL channel. */
typedef struct er_device_channel {
	const char *entity_id;
	hal_pin_t pin;
	hal_gpio_pull_t pull; /**< Inputs only. */
	uint32_t pwm_frequency_hz; /**< Outputs: zero selects GPIO, non-zero PWM. */
} er_device_channel_t;

typedef struct er_device_config {
	const hq_entity_device_desc_t *contract;
	hq_entity_value_t *storage;
	size_t storage_capacity;
	const er_device_channel_t *channels;
	size_t channel_count;
	uint32_t heartbeat_timeout_ms; /**< Zero selects the liveness default. */
	uint32_t (*now_ms)(void *context); /**< Optional; defaults to the OSAL clock. */
	void *now_ms_context;
} er_device_config_t;

/** Caller-owned instance; its fields are private to er_device.c. */
typedef struct er_device {
	hq_entity_t dev;
	hq_liveness_t liveness;
	hq_liveness_clock_t clock;
	hq_level_input_t inputs[ER_DEVICE_MAX_CHANNELS];
	hq_output_t outputs[ER_DEVICE_MAX_CHANNELS];
	bool input_initialized[ER_DEVICE_MAX_CHANNELS];
	bool output_initialized[ER_DEVICE_MAX_CHANNELS];
	bool mqtt_started;
	bool initialized;
} er_device_t;

/**
 * Build the runtime from a generated contract table, attach every input/output
 * entity to its mapped HAL channel, and start the entity MQTT adapter.
 * The selected integration must already be initialized. The contract, storage,
 * channel strings and descriptors must remain valid until er_device_deinit().
 */
bool er_device_init(er_device_t *device, const er_device_config_t *config);
void er_device_deinit(er_device_t *device);

/**
 * Run one iteration in the owner's single stepping task: poll HAL blocks,
 * dispatch queued MQTT work, supervise the controller heartbeat only while the
 * game is active, and publish a resulting fail-safe change.
 */
hq_integration_result_t er_device_step(er_device_t *device);

#ifdef __cplusplus
}
#endif

#endif /* ER_DEVICE_H */
