#ifndef HQ_OUTPUT_H
#define HQ_OUTPUT_H

#include <stdbool.h>
#include <stdint.h>

#include "hal_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_OUTPUT_INITIALIZER { 0 }
#define HQ_OUTPUT_DEFAULT_LEVEL 100u

typedef enum hq_output_kind {
	HQ_OUTPUT_KIND_GPIO = 0,
	HQ_OUTPUT_KIND_PWM = 1
} hq_output_kind_t;

typedef struct hq_output_config {
	hq_output_kind_t kind;
	hal_pin_t pin;
	uint32_t frequency_hz;
	bool invert;
} hq_output_config_t;

typedef struct hq_output {
	hq_output_config_t config;
	bool initialized;
	bool on;
	uint32_t level;
	bool pulse_active;
	/* Logical state before the running pulse; valid while pulse_active. */
	bool on_before_pulse;
	uint32_t pulse_started_ms;
	uint32_t pulse_duration_ms;
} hq_output_t;

/**
 * Initialize one GPIO or PWM output in the off state.  frequency_hz is
 * required for PWM and ignored for GPIO.  The initial level is 100 percent.
 * The caller zero-initializes out, for example with HQ_OUTPUT_INITIALIZER.
 */
hal_status_t hq_output_init(hq_output_t *out, const hq_output_config_t *cfg);

/**
 * Set the logical on state and level in percent (0..100).  GPIO ignores level.
 * A successful call cancels an active pulse.  The level is retained while off
 * and is used by the next pulse.
 */
hal_status_t hq_output_set(hq_output_t *out, bool on, uint32_t level);

/** Turn the output on at its current level and switch it off after ms. */
hal_status_t hq_output_pulse(hq_output_t *out, uint32_t ms, uint32_t now_ms);

/** Finish an expired pulse.  Unsigned elapsed time handles counter wrap. */
void hq_output_poll(hq_output_t *out, uint32_t now_ms);

/**
 * Invert the electrical output and immediately reapply the current state.
 * For PWM this complements the duty cycle; the logical on state is unchanged.
 */
hal_status_t hq_output_set_invert(hq_output_t *out, bool invert);

#ifdef __cplusplus
}
#endif

#endif
