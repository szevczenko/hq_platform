#ifndef ER_DEVICE_H
#define ER_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hal_gpio.h"
#include "hq_entity.h"
#include "hq_entity_blocks.h"
#include "hq_liveness.h"
#include "hq_level_input.h"
#include "hq_output.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER_DEVICE_MAX_CHANNELS HQ_ENTITY_MAX_HANDLERS

/** One contract entity and its simulated or physical I/O channel. */
typedef struct er_device_channel {
	const char *entity_id;
	hal_pin_t pin;
	hal_gpio_pull_t pull; /**< Inputs only. */
	uint32_t pwm_frequency_hz; /**< Outputs: zero selects GPIO, non-zero PWM. */
	const hq_rfid_driver_t *rfid_driver; /**< RFID readers only. */
	void *rfid_context;
} er_device_channel_t;

/** Transport callbacks; start and step return zero on success. */
typedef struct er_device_integration {
	void *context;
	int (*start)(hq_entity_t *dev, void *context);
	int (*step)(hq_entity_t *dev, uint32_t now_ms, void *context);
	void (*stop)(hq_entity_t *dev, void *context);
	/** Optional single-consumer heartbeat flag, polled in the stepping task. */
	bool (*take_heartbeat)(void *context);
} er_device_integration_t;

typedef struct er_device_config {
	const hq_entity_device_desc_t *contract;
	hq_entity_value_t *storage;
	size_t storage_capacity;
	const er_device_channel_t *channels;
	size_t channel_count;
	uint32_t heartbeat_timeout_ms; /**< Zero selects the liveness default. */
	uint32_t (*now_ms)(void *context); /**< Optional; defaults to the OSAL clock. */
	void *now_ms_context;
	const er_device_integration_t *integration;
	/**
	 * Directory of this device's stored parameters, one file per parameter,
	 * on the mounted hq_storage. NULL keeps parameters in RAM only.
	 */
	const char *storage_dir;
} er_device_config_t;

#define ER_DEVICE_STORAGE_DIR_CAPACITY 32u
/**
 * Longest stored string or enum value, including the terminator: the largest
 * max_length of a contract string (255) fits.
 */
#define ER_DEVICE_STORED_TEXT_CAPACITY 256u

/** Context of the parameter store; private to er_device.c. */
typedef struct er_device_param_store {
	char dir[ER_DEVICE_STORAGE_DIR_CAPACITY];
	char text[ER_DEVICE_STORED_TEXT_CAPACITY];
} er_device_param_store_t;

/** Caller-owned instance; its fields are private to er_device.c. */
typedef struct er_device {
	hq_entity_t dev;
	hq_liveness_t liveness;
	hq_liveness_clock_t clock;
	hq_level_input_t inputs[ER_DEVICE_MAX_CHANNELS];
	hq_output_t outputs[ER_DEVICE_MAX_CHANNELS];
	bool input_initialized[ER_DEVICE_MAX_CHANNELS];
	bool output_initialized[ER_DEVICE_MAX_CHANNELS];
	bool rfid_initialized[ER_DEVICE_MAX_CHANNELS];
	er_device_integration_t integration;
	er_device_param_store_t param_store;
	bool integration_started;
	bool initialized;
} er_device_t;

/**
 * Mount the parameter storage of the application, formatting it when it cannot
 * be mounted (first boot). device is the littlefs partition label on ESP and
 * the image file path on POSIX. Release it with hq_storage_deinit().
 */
bool er_device_storage_start(const char *device, const char *mount_point);

/**
 * Build the runtime from a generated contract table, attach every input/output
 * entity to its mapped HAL channel, and start the selected entity adapter.
 * With storage_dir set, the storage must be mounted; stored parameters are
 * loaded before any output is opened.
 * The contract, storage, channel strings, descriptors and integration context
 * must remain valid until er_device_deinit().
 */
bool er_device_init(er_device_t *device, const er_device_config_t *config);
void er_device_deinit(er_device_t *device);

/**
 * Apply a controller heartbeat in the device's single stepping task. While the
 * game is active it feeds the watchdog and clears a latched fail-safe; no
 * output moves. It never makes the game active.
 */
void er_device_on_controller_heartbeat(er_device_t *device, uint32_t seq);

/**
 * Run one iteration in the owner's single stepping task: poll HAL blocks,
 * dispatch queued transport work, supervise the controller heartbeat only while
 * the game is active, and publish a resulting fail-safe change. A lost
 * heartbeat latches the fail-safe and leaves the game active. If "reset" clears
 * the latch while the heartbeat is still missing, the timeout starts again.
 *
 * @return Zero on success, or the transport's first negative error code.
 */
int er_device_step(er_device_t *device);

#ifdef __cplusplus
}
#endif

#endif /* ER_DEVICE_H */
