#ifndef HQ_ENTITY_BLOCKS_H
#define HQ_ENTITY_BLOCKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_entity.h"
#include "hq_level_input.h"
#include "hq_output.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS HQ_ENTITY_MAX_HANDLERS
#define HQ_RFID_UID_MAX_LEN 10u
#define HQ_RFID_UID_HEX_CAPACITY (HQ_RFID_UID_MAX_LEN * 2u + 1u)

typedef struct hq_rfid_driver {
	/* *len is the uid capacity on entry and its byte length on return. */
	bool (*poll)(void *ctx, uint8_t *uid, size_t *len);
} hq_rfid_driver_t;

/* Attachments use a fixed table.  The device, its descriptors and the I/O
 * objects must remain valid while attached; attach again after reinitializing
 * the device.  As with the entity runtime, one task must serialize all calls. */

/**
 * Attach a debounced level input to an input entity.  The current invert and
 * debounce_ms parameters are applied immediately and later parameter changes
 * update the input.  The input's change callback is owned by the block.
 */
hq_entity_status_t hq_block_input_attach(hq_entity_t *dev,
					 const char *entity_id,
					 hq_level_input_t *level_input);

/**
 * Copy the parameters of an output entity that must be known before the output
 * is initialized (invert) into config.  Call it before hq_output_init() so an
 * inverted output is never energised while the device starts.
 */
hq_entity_status_t hq_block_output_configure(hq_entity_t *dev,
					     const char *entity_id,
					     hq_output_config_t *config);

/**
 * Attach an output to an output entity.  The current invert parameter and
 * output state are applied immediately.  The block handles set and pulse,
 * follows invert changes, and applies failsafe when the entity runtime enters
 * its fail-safe state.  Fail-safe cancels a running pulse; with failsafe "hold"
 * the output returns to its state from before the pulse.  The reset command
 * cancels a pulse and turns the output logically off.
 */
hq_entity_status_t hq_block_output_attach(hq_entity_t *dev,
					  const char *entity_id,
					  hq_output_t *output);

/**
 * Attach an injected RFID driver to an rfid_reader entity.  The driver and its
 * context must remain valid while attached.  Polling synchronizes present and
 * the lowercase hexadecimal uid, emits tag_detected once for each presentation
 * and tag_removed when the card disappears.  A different uid read without an
 * empty poll in between ends the old presentation and starts a new one.  No chip-specific driver is
 * included.
 */
hq_entity_status_t hq_block_rfid_attach(hq_entity_t *dev, const char *entity_id,
					const hq_rfid_driver_t *drv, void *ctx);

/**
 * Poll every block attached to dev.  now_ms is also the timestamp used by a
 * pulse command dispatched since the previous poll.  State is synchronized
 * after polling, including the initial input sample, expired output pulses and
 * RFID presentation changes.
 */
void hq_blocks_poll(hq_entity_t *dev, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_BLOCKS_H */
