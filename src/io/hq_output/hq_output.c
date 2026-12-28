#include "hq_output.h"

#include <stddef.h>
#include <string.h>

#include "hal_gpio.h"
#include "hal_pwm.h"

static hal_status_t write_state(const hq_output_t *out, bool on, uint32_t level,
				bool invert)
{
	float duty;

	if (out->config.kind == HQ_OUTPUT_KIND_GPIO) {
		return hal_gpio_write(out->config.pin, on != invert);
	}

	duty = on ? (float)level : HAL_PWM_DUTY_MIN_PERCENT;
	if (invert) {
		duty = HAL_PWM_DUTY_MAX_PERCENT - duty;
	}
	return hal_pwm_set_duty(out->config.pin, duty);
}

hal_status_t hq_output_init(hq_output_t *out, const hq_output_config_t *cfg)
{
	hq_output_config_t config;
	hal_status_t status;

	if (out == NULL || cfg == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (out->initialized) {
		return HAL_ERR_ALREADY_INITIALIZED;
	}

	config = *cfg;
	if (config.pin == HAL_PIN_NONE) {
		return HAL_ERR_INVALID_PIN;
	}
	if ((config.kind != HQ_OUTPUT_KIND_GPIO &&
	     config.kind != HQ_OUTPUT_KIND_PWM) ||
	    (config.kind == HQ_OUTPUT_KIND_PWM && config.frequency_hz == 0u)) {
		return HAL_ERR_INVALID_ARGUMENT;
	}

	if (config.kind == HQ_OUTPUT_KIND_GPIO) {
		const hal_gpio_config_t gpio_config = {
			.pin = config.pin,
			.polarity = HAL_POLARITY_ACTIVE_HIGH,
			.pull = HAL_GPIO_PULL_NONE,
			.output = true,
		};
		status = hal_gpio_init(&gpio_config);
	} else {
		const hal_pwm_config_t pwm_config = {
			.pin = config.pin,
			.frequency_hz = config.frequency_hz,
			.polarity = HAL_POLARITY_ACTIVE_HIGH,
		};
		status = hal_pwm_init(&pwm_config);
	}
	if (status != HAL_OK) {
		return status;
	}

	memset(out, 0, sizeof(*out));
	out->config = config;
	out->level = HQ_OUTPUT_DEFAULT_LEVEL;
	status = write_state(out, false, out->level, out->config.invert);
	if (status != HAL_OK) {
		if (out->config.kind == HQ_OUTPUT_KIND_GPIO) {
			(void)hal_gpio_deinit(out->config.pin);
		} else {
			(void)hal_pwm_deinit(out->config.pin);
		}
		memset(out, 0, sizeof(*out));
		return status;
	}

	out->initialized = true;
	return HAL_OK;
}

hal_status_t hq_output_set(hq_output_t *out, bool on, uint32_t level)
{
	hal_status_t status;

	if (out == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (!out->initialized) {
		return HAL_ERR_NOT_INITIALIZED;
	}
	if (level > 100u) {
		return HAL_ERR_OUT_OF_RANGE;
	}

	status = write_state(out, on, level, out->config.invert);
	if (status != HAL_OK) {
		return status;
	}

	out->on = on;
	out->level = level;
	out->pulse_active = false;
	out->pulse_started_ms = 0u;
	out->pulse_duration_ms = 0u;
	return HAL_OK;
}

hal_status_t hq_output_pulse(hq_output_t *out, uint32_t ms, uint32_t now_ms)
{
	hal_status_t status;

	if (out == NULL || ms == 0u) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (!out->initialized) {
		return HAL_ERR_NOT_INITIALIZED;
	}

	status = write_state(out, true, out->level, out->config.invert);
	if (status != HAL_OK) {
		return status;
	}

	/* A retriggered pulse keeps the state from before the first one. */
	if (!out->pulse_active) {
		out->on_before_pulse = out->on;
	}
	out->on = true;
	out->pulse_active = true;
	out->pulse_started_ms = now_ms;
	out->pulse_duration_ms = ms;
	return HAL_OK;
}

void hq_output_poll(hq_output_t *out, uint32_t now_ms)
{
	uint32_t elapsed_ms;

	if (out == NULL || !out->initialized || !out->pulse_active) {
		return;
	}

	elapsed_ms = (uint32_t)(now_ms - out->pulse_started_ms);
	if (elapsed_ms < out->pulse_duration_ms) {
		return;
	}

	if (write_state(out, false, out->level, out->config.invert) == HAL_OK) {
		out->on = false;
		out->pulse_active = false;
		out->pulse_started_ms = 0u;
		out->pulse_duration_ms = 0u;
	}
}

hal_status_t hq_output_set_invert(hq_output_t *out, bool invert)
{
	hal_status_t status;

	if (out == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (!out->initialized) {
		return HAL_ERR_NOT_INITIALIZED;
	}
	if (out->config.invert == invert) {
		return HAL_OK;
	}

	status = write_state(out, out->on, out->level, invert);
	if (status != HAL_OK) {
		return status;
	}
	out->config.invert = invert;
	return HAL_OK;
}
