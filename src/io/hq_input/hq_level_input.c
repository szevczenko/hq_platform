#include "hq_level_input.h"

#include <stddef.h>
#include <string.h>

hal_status_t hq_level_input_init(hq_level_input_t *in,
				 const hq_level_input_config_t *cfg)
{
	hal_gpio_config_t gpio_config;
	hal_status_t status;

	if (in == NULL || cfg == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (in->initialized) {
		return HAL_ERR_ALREADY_INITIALIZED;
	}
	if (cfg->pin == HAL_PIN_NONE) {
		return HAL_ERR_INVALID_PIN;
	}

	gpio_config.pin = cfg->pin;
	gpio_config.polarity = HAL_POLARITY_ACTIVE_HIGH;
	gpio_config.pull = cfg->pull;
	gpio_config.output = false;
	status = hal_gpio_init(&gpio_config);
	if (status != HAL_OK) {
		return status;
	}

	memset(in, 0, sizeof(*in));
	in->config = *cfg;
	in->initialized = true;
	return HAL_OK;
}

void hq_level_input_poll(hq_level_input_t *in, uint32_t now_ms)
{
	bool raw_level;
	bool sampled_level;

	if (in == NULL || !in->initialized ||
	    hal_gpio_read(in->config.pin, &raw_level) != HAL_OK) {
		return;
	}
	sampled_level = raw_level != in->config.invert;

	if (!in->sample_initialized) {
		in->sample_initialized = true;
		in->candidate_level = sampled_level;
		in->level = sampled_level;
		in->candidate_changed_at_ms = now_ms;
		return;
	}

	if (sampled_level != in->candidate_level) {
		in->candidate_level = sampled_level;
		in->candidate_changed_at_ms = now_ms;
	}

	if (in->candidate_level != in->level &&
	    (uint32_t)(now_ms - in->candidate_changed_at_ms) >=
		    in->config.debounce_ms) {
		in->level = in->candidate_level;
		if (in->config.on_change != NULL) {
			in->config.on_change(in->level, in->config.context);
		}
	}
}

void hq_level_input_deinit(hq_level_input_t *in)
{
	if (in == NULL || !in->initialized) {
		return;
	}
	(void)hal_gpio_deinit(in->config.pin);
	memset(in, 0, sizeof(*in));
}
