#ifndef HQ_LEVEL_INPUT_H
#define HQ_LEVEL_INPUT_H

#include <stdbool.h>
#include <stdint.h>

#include "hal_gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_LEVEL_INPUT_INITIALIZER { 0 }

typedef void (*hq_level_input_change_fn_t)(bool level, void *context);

typedef struct hq_level_input_config {
	hal_pin_t pin;
	hal_gpio_pull_t pull;
	bool invert;
	uint32_t debounce_ms;
	hq_level_input_change_fn_t on_change;
	void *context;
} hq_level_input_config_t;

typedef struct hq_level_input {
	hq_level_input_config_t config;
	bool initialized;
	bool sample_initialized;
	bool candidate_level;
	bool level;
	uint32_t candidate_changed_at_ms;
} hq_level_input_t;

/**
 * Initialize a debounced GPIO input. The caller zero-initializes in, for
 * example with HQ_LEVEL_INPUT_INITIALIZER. The first poll establishes the
 * initial level without calling on_change.
 */
hal_status_t hq_level_input_init(hq_level_input_t *in,
				 const hq_level_input_config_t *cfg);

/** Sample the input and report a candidate level held for debounce_ms. */
void hq_level_input_poll(hq_level_input_t *in, uint32_t now_ms);

void hq_level_input_deinit(hq_level_input_t *in);

#ifdef __cplusplus
}
#endif

#endif
