#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hal_gpio.h"
#include "hal_pwm.h"
#include "hq_entity_blocks.h"
#include "unity.h"

#define TEST_INPUT_PIN 10u
#define TEST_OUTPUT_PIN 20u
#define TEST_PIN_COUNT 64u
#define TEST_STORAGE_CAPACITY 7u

static const hq_entity_field_desc_t input_state[] = {
	{
		.id = "active",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = { .type = HQ_ENTITY_VALUE_BOOL,
				   .as.boolean = false },
	},
};

static const char *const input_events[] = { "activated", "deactivated" };

static const hq_entity_field_desc_t input_parameters[] = {
	{
		.id = "invert",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = { .type = HQ_ENTITY_VALUE_BOOL,
				   .as.boolean = false },
	},
	{
		.id = "debounce_ms",
		.type = HQ_ENTITY_VALUE_UINT,
		.default_value = { .type = HQ_ENTITY_VALUE_UINT,
				   .as.uint_value = 20u },
		.min = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 0u },
		.max = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 5000u },
	},
};

static const hq_entity_field_desc_t output_state[] = {
	{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL },
	{
		.id = "level",
		.type = HQ_ENTITY_VALUE_UINT,
		.min = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 0u },
		.max = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 100u },
	},
};

static const hq_entity_field_desc_t output_set_parameters[] = {
	{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .required = true },
	{
		.id = "level",
		.type = HQ_ENTITY_VALUE_UINT,
		.min = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 0u },
		.max = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 100u },
	},
};

static const hq_entity_field_desc_t output_pulse_parameters[] = {
	{
		.id = "ms",
		.type = HQ_ENTITY_VALUE_UINT,
		.required = true,
		.min = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 1u },
		.max = { .type = HQ_ENTITY_VALUE_UINT,
			 .as.uint_value = 600000u },
	},
};

static const hq_entity_command_desc_t output_commands[] = {
	{
		.id = "set",
		.wire_name = "out1.set",
		.params = output_set_parameters,
		.param_count = 2u,
	},
	{
		.id = "pulse",
		.wire_name = "out1.pulse",
		.params = output_pulse_parameters,
		.param_count = 1u,
	},
};

static const char *const failsafe_values[] = { "off", "on", "hold" };

static const hq_entity_field_desc_t output_parameters[] = {
	{
		.id = "invert",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = { .type = HQ_ENTITY_VALUE_BOOL,
				   .as.boolean = false },
	},
	{
		.id = "failsafe",
		.type = HQ_ENTITY_VALUE_ENUM,
		.default_value = { .type = HQ_ENTITY_VALUE_ENUM,
				   .as.string = "off" },
		.enum_values = failsafe_values,
		.enum_value_count = 3u,
	},
};

static const hq_entity_desc_t entities[] = {
	{
		.id = "in1",
		.name = "Input 1",
		.type = "input",
		.state = input_state,
		.state_count = 1u,
		.events = input_events,
		.event_count = 2u,
		.parameters = input_parameters,
		.parameter_count = 2u,
	},
	{
		.id = "out1",
		.name = "Output 1",
		.type = "output",
		.state = output_state,
		.state_count = 2u,
		.commands = output_commands,
		.command_count = 2u,
		.parameters = output_parameters,
		.parameter_count = 2u,
	},
};

static const hq_entity_device_desc_t device_desc = {
	.id = "blocks_test",
	.name = "Entity blocks test",
	.entities = entities,
	.entity_count = 2u,
};

typedef struct fake_gpio_pin {
	bool initialized;
	bool output;
	bool level;
	unsigned int writes;
} fake_gpio_pin_t;

static fake_gpio_pin_t s_pins[TEST_PIN_COUNT];
static hq_entity_t s_dev;
static hq_entity_value_t s_storage[TEST_STORAGE_CAPACITY];
static hq_level_input_t s_input;
static hq_output_t s_output;
static unsigned int s_event_count;
static const char *s_last_event;
static bool s_event_state;

/* The POSIX GPIO backend cannot inject input edges.  This HAL double supplies
 * those edges while the real entity, block, debounce and output code runs. */
hal_status_t hal_gpio_init(const hal_gpio_config_t *config)
{
	fake_gpio_pin_t *pin;

	if (config == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (config->pin == HAL_PIN_NONE || config->pin >= TEST_PIN_COUNT) {
		return HAL_ERR_INVALID_PIN;
	}
	pin = &s_pins[config->pin];
	if (pin->initialized) {
		return HAL_ERR_ALREADY_INITIALIZED;
	}
	pin->initialized = true;
	pin->output = config->output;
	pin->level = !config->output && config->pull == HAL_GPIO_PULL_UP;
	pin->writes = 0u;
	return HAL_OK;
}

hal_status_t hal_gpio_write(hal_pin_t pin_id, bool active)
{
	fake_gpio_pin_t *pin;

	if (pin_id == HAL_PIN_NONE || pin_id >= TEST_PIN_COUNT) {
		return HAL_ERR_INVALID_PIN;
	}
	pin = &s_pins[pin_id];
	if (!pin->initialized) {
		return HAL_ERR_NOT_INITIALIZED;
	}
	if (!pin->output) {
		return HAL_ERR_NOT_SUPPORTED;
	}
	pin->level = active;
	pin->writes++;
	return HAL_OK;
}

hal_status_t hal_gpio_read(hal_pin_t pin_id, bool *active)
{
	const fake_gpio_pin_t *pin;

	if (active == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (pin_id == HAL_PIN_NONE || pin_id >= TEST_PIN_COUNT) {
		return HAL_ERR_INVALID_PIN;
	}
	pin = &s_pins[pin_id];
	if (!pin->initialized) {
		return HAL_ERR_NOT_INITIALIZED;
	}
	*active = pin->level;
	return HAL_OK;
}

hal_status_t hal_gpio_deinit(hal_pin_t pin_id)
{
	if (pin_id == HAL_PIN_NONE || pin_id >= TEST_PIN_COUNT) {
		return HAL_ERR_INVALID_PIN;
	}
	if (!s_pins[pin_id].initialized) {
		return HAL_ERR_NOT_INITIALIZED;
	}
	memset(&s_pins[pin_id], 0, sizeof(s_pins[pin_id]));
	return HAL_OK;
}

hal_status_t hal_pwm_init(const hal_pwm_config_t *config)
{
	(void)config;
	return HAL_OK;
}

hal_status_t hal_pwm_set_duty(hal_pin_t pin, float duty_percent)
{
	(void)pin;
	(void)duty_percent;
	return HAL_OK;
}

hal_status_t hal_pwm_deinit(hal_pin_t pin)
{
	(void)pin;
	return HAL_OK;
}

static void record_event(hq_entity_t *dev, const char *entity,
			 const char *event, const hq_entity_value_t *data,
			 size_t count, void *user)
{
	bool active = false;

	(void)data;
	(void)count;
	(void)user;
	s_event_count++;
	s_last_event = event;
	TEST_ASSERT_EQUAL_STRING("in1", entity);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(dev, entity, "active",
						 &active));
	s_event_state = active;
}

static void init_device(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&s_dev, &device_desc, s_storage,
					     TEST_STORAGE_CAPACITY));
}

static void init_output(void)
{
	const hq_output_config_t config = {
		.kind = HQ_OUTPUT_KIND_GPIO,
		.pin = TEST_OUTPUT_PIN,
		.frequency_hz = 0u,
		.invert = false,
	};

	init_device();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hq_output_init(&s_output, &config));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_block_output_attach(
						    &s_dev, "out1", &s_output));
}

static void init_input(void)
{
	const hq_level_input_config_t config = {
		.pin = TEST_INPUT_PIN,
		.pull = HAL_GPIO_PULL_DOWN,
		.invert = false,
		.debounce_ms = 0u,
		.on_change = NULL,
		.context = NULL,
	};

	init_device();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hq_level_input_init(&s_input, &config));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_block_input_attach(&s_dev, "in1", &s_input));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_event(&s_dev, record_event, NULL));
}

static void dispatch_set(bool on, bool include_level, uint32_t level)
{
	hq_entity_value_t params[2] = {
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = on },
		{ .id = "level",
		  .type = HQ_ENTITY_VALUE_UINT,
		  .as.uint_value = level },
	};
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_dev, "out1.set", params,
						 include_level ? 2u : 1u,
						 &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
}

static void set_failsafe(const char *mode)
{
	hq_entity_value_t value = {
		.id = "failsafe",
		.type = HQ_ENTITY_VALUE_ENUM,
		.as.string = mode,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_set(&s_dev, "out1", "failsafe",
						  &value));
}

static void assert_output_state(bool on, uint32_t level)
{
	bool entity_on = !on;
	uint32_t entity_level = 0u;

	TEST_ASSERT_EQUAL_INT(on, s_pins[TEST_OUTPUT_PIN].level);
	TEST_ASSERT_EQUAL_INT(on, s_output.on);
	TEST_ASSERT_EQUAL_UINT32(level, s_output.level);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&s_dev, "out1", "on",
						 &entity_on));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_uint(&s_dev, "out1", "level",
						 &entity_level));
	TEST_ASSERT_EQUAL_INT(on, entity_on);
	TEST_ASSERT_EQUAL_UINT32(level, entity_level);
}

static void test_set_command_changes_hal_pin_and_entity_state(void)
{
	unsigned int writes;

	init_output();
	assert_output_state(false, 100u);
	writes = s_pins[TEST_OUTPUT_PIN].writes;

	dispatch_set(true, true, 40u);
	TEST_ASSERT_EQUAL_UINT(writes + 1u, s_pins[TEST_OUTPUT_PIN].writes);
	assert_output_state(true, 40u);

	dispatch_set(false, false, 0u);
	assert_output_state(false, 40u);
}

static void test_pulse_command_uses_poll_clock_and_expires(void)
{
	hq_entity_value_t param = {
		.id = "ms",
		.type = HQ_ENTITY_VALUE_UINT,
		.as.uint_value = 20u,
	};
	hq_entity_command_result_t result = { 0 };

	init_output();
	hq_blocks_poll(&s_dev, 100u);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_dev, "out1.pulse", &param,
						 1u, &result));
	assert_output_state(true, 100u);
	TEST_ASSERT_TRUE(s_output.pulse_active);

	hq_blocks_poll(&s_dev, 119u);
	assert_output_state(true, 100u);
	hq_blocks_poll(&s_dev, 120u);
	assert_output_state(false, 100u);
	TEST_ASSERT_FALSE(s_output.pulse_active);
}

static void test_invert_parameter_reapplies_hal_pin(void)
{
	hq_entity_value_t value = {
		.id = "invert",
		.type = HQ_ENTITY_VALUE_BOOL,
		.as.boolean = true,
	};

	init_output();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_set(&s_dev, "out1", "invert",
						  &value));
	TEST_ASSERT_TRUE(s_pins[TEST_OUTPUT_PIN].level);
	TEST_ASSERT_FALSE(s_output.on);

	dispatch_set(true, true, 75u);
	TEST_ASSERT_FALSE(s_pins[TEST_OUTPUT_PIN].level);
	TEST_ASSERT_TRUE(s_output.on);
}

static void test_failsafe_off_turns_output_off(void)
{
	init_output();
	dispatch_set(true, true, 60u);
	set_failsafe("off");

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	assert_output_state(false, 60u);
}

static void test_failsafe_on_turns_output_on(void)
{
	init_output();
	dispatch_set(false, true, 65u);
	set_failsafe("on");

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	assert_output_state(true, 65u);
}

static void test_failsafe_hold_preserves_either_state(void)
{
	init_output();
	dispatch_set(true, true, 70u);
	set_failsafe("hold");

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	assert_output_state(true, 70u);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_clear_failsafe(&s_dev));
	dispatch_set(false, false, 0u);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	assert_output_state(false, 70u);
}

static void test_input_emits_events_only_after_debounced_edges(void)
{
	bool active = true;

	init_input();
	TEST_ASSERT_EQUAL_UINT32(20u, s_input.config.debounce_ms);
	hq_blocks_poll(&s_dev, 0u);
	TEST_ASSERT_EQUAL_UINT(0u, s_event_count);

	s_pins[TEST_INPUT_PIN].level = true;
	hq_blocks_poll(&s_dev, 10u);
	hq_blocks_poll(&s_dev, 29u);
	TEST_ASSERT_EQUAL_UINT(0u, s_event_count);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&s_dev, "in1", "active",
						 &active));
	TEST_ASSERT_FALSE(active);

	hq_blocks_poll(&s_dev, 30u);
	TEST_ASSERT_EQUAL_UINT(1u, s_event_count);
	TEST_ASSERT_EQUAL_STRING("activated", s_last_event);
	TEST_ASSERT_TRUE(s_event_state);

	s_pins[TEST_INPUT_PIN].level = false;
	hq_blocks_poll(&s_dev, 40u);
	hq_blocks_poll(&s_dev, 59u);
	TEST_ASSERT_EQUAL_UINT(1u, s_event_count);
	hq_blocks_poll(&s_dev, 60u);
	TEST_ASSERT_EQUAL_UINT(2u, s_event_count);
	TEST_ASSERT_EQUAL_STRING("deactivated", s_last_event);
	TEST_ASSERT_FALSE(s_event_state);
}

void setUp(void)
{
	memset(s_pins, 0, sizeof(s_pins));
	memset(&s_dev, 0, sizeof(s_dev));
	memset(s_storage, 0, sizeof(s_storage));
	memset(&s_input, 0, sizeof(s_input));
	memset(&s_output, 0, sizeof(s_output));
	s_event_count = 0u;
	s_last_event = NULL;
	s_event_state = false;
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_set_command_changes_hal_pin_and_entity_state);
	RUN_TEST(test_pulse_command_uses_poll_clock_and_expires);
	RUN_TEST(test_invert_parameter_reapplies_hal_pin);
	RUN_TEST(test_failsafe_off_turns_output_off);
	RUN_TEST(test_failsafe_on_turns_output_on);
	RUN_TEST(test_failsafe_hold_preserves_either_state);
	RUN_TEST(test_input_emits_events_only_after_debounced_edges);
	return UNITY_END();
}
