/**
 * @file hq_puzzle_gpio_input.c
 * @brief Sample puzzle: a digital input solves the puzzle when it is active.
 *
 * Test/sample implementation of the hq_puzzle vtable: the digital level comes
 * from an injected callback, so no HAL and no hardware are involved and the
 * component keeps its downward-only dependencies (02-escape-room.md, section
 * 3).
 */

#include "hq_puzzle_gpio_input.h"

#include <string.h>

#include "hq_puzzle_registry.h"

static hq_puzzle_status_t gpio_input_start(hq_puzzle_t *puzzle)
{
	hq_puzzle_gpio_input_t *gpio = (hq_puzzle_gpio_input_t *)puzzle->impl;

	if (gpio == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	/* Arm the input: the sample counter belongs to one start/stop cycle. */
	gpio->samples = 0;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t gpio_input_stop(hq_puzzle_t *puzzle)
{
	hq_puzzle_gpio_input_t *gpio = (hq_puzzle_gpio_input_t *)puzzle->impl;

	if (gpio == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	/* The input is passive: stopping only disarms the sampling. */
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t gpio_input_solve(hq_puzzle_t *puzzle,
					   hq_puzzle_solve_reason_t reason)
{
	hq_puzzle_gpio_input_t *gpio = (hq_puzzle_gpio_input_t *)puzzle->impl;

	(void)reason;
	if (gpio == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	gpio->solves++;
	return HQ_PUZZLE_OK;
}

static hq_puzzle_status_t gpio_input_read(hq_puzzle_t *puzzle, const char *key,
					  hq_puzzle_value_t *value)
{
	hq_puzzle_gpio_input_t *gpio = (hq_puzzle_gpio_input_t *)puzzle->impl;

	if (gpio == NULL || key == NULL || value == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	memset(value, 0, sizeof(*value));
	if (strcmp(key, "level") == 0 || strcmp(key, "active_level") == 0) {
		bool level;

		if (gpio->read_level == NULL) {
			return HQ_PUZZLE_ERR_UNSUPPORTED;
		}
		level = gpio->read_level(gpio->context);
		value->type = HQ_PUZZLE_VALUE_BOOL;
		value->as.boolean =
			strcmp(key, "level") == 0 ? level : gpio->active_level;
		return HQ_PUZZLE_OK;
	}
	if (strcmp(key, "samples") == 0) {
		value->type = HQ_PUZZLE_VALUE_INT;
		value->as.integer = (int32_t)gpio->samples;
		return HQ_PUZZLE_OK;
	}
	if (strcmp(key, "solved") == 0) {
		value->type = HQ_PUZZLE_VALUE_BOOL;
		value->as.boolean = hq_puzzle_is_solved(puzzle);
		return HQ_PUZZLE_OK;
	}
	return HQ_PUZZLE_ERR_UNKNOWN_KEY;
}

static hq_puzzle_status_t gpio_input_write(hq_puzzle_t *puzzle, const char *key,
					   const hq_puzzle_value_t *value)
{
	hq_puzzle_gpio_input_t *gpio = (hq_puzzle_gpio_input_t *)puzzle->impl;

	if (gpio == NULL || key == NULL || value == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (strcmp(key, "active_level") == 0) {
		if (value->type != HQ_PUZZLE_VALUE_BOOL) {
			return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
		}
		gpio->active_level = value->as.boolean;
		return HQ_PUZZLE_OK;
	}
	return HQ_PUZZLE_ERR_UNKNOWN_KEY;
}

static const hq_puzzle_ops_t hq_puzzle_gpio_input_ops = {
	.start = gpio_input_start,
	.stop = gpio_input_stop,
	.solve = gpio_input_solve,
	.read = gpio_input_read,
	.write = gpio_input_write,
};

const hq_puzzle_desc_t hq_puzzle_gpio_input_desc = {
	.id = HQ_PUZZLE_GPIO_INPUT_DEFAULT_ID,
	.name = HQ_PUZZLE_GPIO_INPUT_DEFAULT_NAME,
	.type = "gpio_input",
	.schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION,
	.ops = &hq_puzzle_gpio_input_ops,
};

/* Registered at compile time: the sample is part of the static puzzle list. */
HQ_PUZZLE_STATIC_REGISTER(hq_puzzle_gpio_input_desc);

hq_puzzle_status_t
hq_puzzle_gpio_input_init(hq_puzzle_gpio_input_t *puzzle,
			  const hq_puzzle_gpio_input_config_t *config)
{
	hq_puzzle_status_t status;

	if (puzzle == NULL || config == NULL || config->read_level == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	memset(puzzle, 0, sizeof(*puzzle));
	puzzle->read_level = config->read_level;
	puzzle->context = config->context;
	puzzle->active_level = config->active_level;
	puzzle->descriptor = hq_puzzle_gpio_input_desc;
	if (config->id != NULL) {
		puzzle->descriptor.id = config->id;
	}
	if (config->name != NULL) {
		puzzle->descriptor.name = config->name;
	}

	status = hq_puzzle_init(&puzzle->base, &puzzle->descriptor, puzzle);
	if (status != HQ_PUZZLE_OK) {
		memset(puzzle, 0, sizeof(*puzzle));
	}
	return status;
}

void hq_puzzle_gpio_input_deinit(hq_puzzle_gpio_input_t *puzzle)
{
	if (puzzle == NULL) {
		return;
	}
	hq_puzzle_deinit(&puzzle->base);
	puzzle->read_level = NULL;
	puzzle->context = NULL;
	puzzle->active_level = false;
	puzzle->samples = 0;
	puzzle->solves = 0;
}

hq_puzzle_status_t hq_puzzle_gpio_input_sample(hq_puzzle_gpio_input_t *puzzle)
{
	bool level;

	if (puzzle == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (!puzzle->base.initialized) {
		return HQ_PUZZLE_ERR_NOT_INITIALIZED;
	}
	if (puzzle->read_level == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	puzzle->samples++;
	level = puzzle->read_level(puzzle->context);
	if (puzzle->base.state != HQ_PUZZLE_STATE_ACTIVE) {
		/* Outside ACTIVE a sample is a diagnostic read only. */
		return HQ_PUZZLE_OK;
	}
	if (level != puzzle->active_level) {
		return HQ_PUZZLE_OK;
	}
	return hq_puzzle_solve(&puzzle->base, HQ_PUZZLE_SOLVE_PLAYER);
}

uint32_t hq_puzzle_gpio_input_samples(const hq_puzzle_gpio_input_t *puzzle)
{
	if (puzzle == NULL) {
		return 0;
	}
	return puzzle->samples;
}

uint32_t hq_puzzle_gpio_input_solves(const hq_puzzle_gpio_input_t *puzzle)
{
	if (puzzle == NULL) {
		return 0;
	}
	return puzzle->solves;
}
