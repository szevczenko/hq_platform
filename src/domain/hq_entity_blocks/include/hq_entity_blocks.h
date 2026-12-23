#ifndef HQ_ENTITY_BLOCKS_H
#define HQ_ENTITY_BLOCKS_H

#include <stdint.h>

#include "hq_entity.h"
#include "hq_level_input.h"
#include "hq_output.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS HQ_ENTITY_MAX_HANDLERS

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
 * Attach an output to an output entity.  The current invert parameter and
 * output state are applied immediately.  The block handles set and pulse,
 * follows invert changes, and applies failsafe when the entity runtime enters
 * its fail-safe state.
 */
hq_entity_status_t hq_block_output_attach(hq_entity_t *dev,
					  const char *entity_id,
					  hq_output_t *output);

/**
 * Poll every block attached to dev.  now_ms is also the timestamp used by a
 * pulse command dispatched since the previous poll.  State is synchronized
 * after polling, including the initial input sample and expired output pulses.
 */
void hq_blocks_poll(hq_entity_t *dev, uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_BLOCKS_H */
