#ifndef HQ_OUTPUT_H
#define HQ_OUTPUT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_OUTPUT_INITIALIZER { 0 }
#define HQ_OUTPUT_DEFAULT_LEVEL 100u
/** Reserved "no pin" value; never a valid pin. */
#define HQ_OUTPUT_PIN_NONE ((hq_output_pin_t)0xFFFFFFFFu)

/** Board pin identifier, numbered as by the platform. */
typedef uint32_t hq_output_pin_t;

typedef enum hq_output_status {
	HQ_OUTPUT_OK = 0,
	HQ_OUTPUT_ERR_INVALID_ARGUMENT = -1,
	HQ_OUTPUT_ERR_INVALID_PIN = -2,
	HQ_OUTPUT_ERR_NOT_INITIALIZED = -3,
	HQ_OUTPUT_ERR_ALREADY_INITIALIZED = -4,
	HQ_OUTPUT_ERR_OUT_OF_RANGE = -5,
	/** The pin or PWM driver refused or failed the operation. */
	HQ_OUTPUT_ERR_DRIVER = -6
} hq_output_status_t;

typedef enum hq_output_kind {
	HQ_OUTPUT_KIND_GPIO = 0,
	HQ_OUTPUT_KIND_PWM = 1
} hq_output_kind_t;

typedef struct hq_output_config {
	hq_output_kind_t kind;
	hq_output_pin_t pin;
	uint32_t frequency_hz;
	bool invert;
} hq_output_config_t;

typedef struct hq_output {
	hq_output_config_t config;
	bool initialized;
	/* The driver polarity chosen at init; it cannot change while open. */
	bool pin_active_low;
	bool on;
	uint32_t level;
	bool pulse_active;
	/* Logical state before the running pulse; valid while pulse_active. */
	bool on_before_pulse;
	uint32_t pulse_started_ms;
	uint32_t pulse_duration_ms;
} hq_output_t;

/**
 * Initialize one GPIO or PWM output.  The pin is driven to logical off, as
 * defined by cfg->invert, before the output driver is enabled, so it never
 * drives the opposite level.  frequency_hz is required
 * for PWM and ignored for GPIO.  The initial level is 100 percent.
 * The caller zero-initializes out, for example with HQ_OUTPUT_INITIALIZER.
 */
hq_output_status_t hq_output_init(hq_output_t *out, const hq_output_config_t *cfg);

/**
 * Set the logical on state and level in percent (0..100).  GPIO ignores level.
 * A successful call cancels an active pulse.  The level is retained while off
 * and is used by the next pulse.
 */
hq_output_status_t hq_output_set(hq_output_t *out, bool on, uint32_t level);

/** Turn the output on at its current level and switch it off after ms. */
hq_output_status_t hq_output_pulse(hq_output_t *out, uint32_t ms, uint32_t now_ms);

/** Finish an expired pulse.  Unsigned elapsed time handles counter wrap. */
void hq_output_poll(hq_output_t *out, uint32_t now_ms);

/**
 * Invert the electrical output and immediately reapply the current state.
 * For PWM this complements the duty cycle; the logical on state is unchanged.
 */
hq_output_status_t hq_output_set_invert(hq_output_t *out, bool invert);

#ifdef __cplusplus
}
#endif

#endif
