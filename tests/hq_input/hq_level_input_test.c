#include <stdbool.h>
#include <stdint.h>

#include "hal_gpio.h"
#include "hq_level_input.h"
#include "unity.h"

static bool s_input_level;
static hal_gpio_config_t s_gpio_config;

hal_status_t hal_gpio_init(const hal_gpio_config_t *config)
{
	if (config == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	s_gpio_config = *config;
	return HAL_OK;
}

hal_status_t hal_gpio_read(hal_pin_t pin, bool *active)
{
	if (active == NULL) {
		return HAL_ERR_INVALID_ARGUMENT;
	}
	if (pin != s_gpio_config.pin) {
		return HAL_ERR_INVALID_PIN;
	}
	*active = s_input_level;
	return HAL_OK;
}

hal_status_t hal_gpio_deinit(hal_pin_t pin)
{
	return pin == s_gpio_config.pin ? HAL_OK : HAL_ERR_INVALID_PIN;
}

typedef struct change_recorder {
	unsigned int count;
	bool last_level;
} change_recorder_t;

static void record_change(bool level, void *context)
{
	change_recorder_t *recorder = context;

	recorder->count++;
	recorder->last_level = level;
}

static hq_level_input_config_t make_config(void *context)
{
	const hq_level_input_config_t config = {
		.pin = 10u,
		.pull = HAL_GPIO_PULL_DOWN,
		.invert = false,
		.debounce_ms = 20u,
		.on_change = record_change,
		.context = context,
	};

	return config;
}

static void test_stable_change_is_reported_after_debounce(void)
{
	hq_level_input_t in = HQ_LEVEL_INPUT_INITIALIZER;
	change_recorder_t recorder = { 0 };
	hq_level_input_config_t config = make_config(&recorder);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hq_level_input_init(&in, &config));
	TEST_ASSERT_FALSE(s_gpio_config.output);
	TEST_ASSERT_EQUAL_INT(HAL_POLARITY_ACTIVE_HIGH, s_gpio_config.polarity);
	TEST_ASSERT_EQUAL_INT(HAL_GPIO_PULL_DOWN, s_gpio_config.pull);

	hq_level_input_poll(&in, 0u);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);
	TEST_ASSERT_FALSE(in.level);

	s_input_level = true;
	hq_level_input_poll(&in, 10u);
	hq_level_input_poll(&in, 29u);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);
	TEST_ASSERT_FALSE(in.level);

	hq_level_input_poll(&in, 30u);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.count);
	TEST_ASSERT_TRUE(recorder.last_level);
	TEST_ASSERT_TRUE(in.level);

	hq_level_input_poll(&in, 100u);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.count);
}

static void test_bounce_shorter_than_debounce_gives_no_change(void)
{
	hq_level_input_t in = HQ_LEVEL_INPUT_INITIALIZER;
	change_recorder_t recorder = { 0 };
	hq_level_input_config_t config = make_config(&recorder);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hq_level_input_init(&in, &config));
	hq_level_input_poll(&in, 0u);

	s_input_level = true;
	hq_level_input_poll(&in, 10u);
	s_input_level = false;
	hq_level_input_poll(&in, 25u);
	hq_level_input_poll(&in, 100u);

	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);
	TEST_ASSERT_FALSE(in.level);

	s_input_level = true;
	hq_level_input_poll(&in, 110u);
	s_input_level = false;
	hq_level_input_poll(&in, 115u);
	s_input_level = true;
	hq_level_input_poll(&in, 120u);
	hq_level_input_poll(&in, 139u);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);

	hq_level_input_poll(&in, 140u);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.count);
	TEST_ASSERT_TRUE(recorder.last_level);
}

static void test_invert_is_applied_before_debounce(void)
{
	hq_level_input_t in = HQ_LEVEL_INPUT_INITIALIZER;
	change_recorder_t recorder = { 0 };
	hq_level_input_config_t config = make_config(&recorder);

	config.invert = true;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hq_level_input_init(&in, &config));
	hq_level_input_poll(&in, 0u);
	TEST_ASSERT_TRUE(in.level);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);

	s_input_level = true;
	hq_level_input_poll(&in, 10u);
	hq_level_input_poll(&in, 30u);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.count);
	TEST_ASSERT_FALSE(recorder.last_level);
	TEST_ASSERT_FALSE(in.level);
}

static void test_debounce_handles_counter_wrap(void)
{
	hq_level_input_t in = HQ_LEVEL_INPUT_INITIALIZER;
	change_recorder_t recorder = { 0 };
	hq_level_input_config_t config = make_config(&recorder);
	const uint32_t changed_at = UINT32_MAX - 5u;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hq_level_input_init(&in, &config));
	hq_level_input_poll(&in, changed_at - 5u);
	s_input_level = true;
	hq_level_input_poll(&in, changed_at);
	hq_level_input_poll(&in, changed_at + 19u);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);
	hq_level_input_poll(&in, changed_at + 20u);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.count);
	TEST_ASSERT_TRUE(in.level);
}

void setUp(void)
{
	s_input_level = false;
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();

	RUN_TEST(test_stable_change_is_reported_after_debounce);
	RUN_TEST(test_bounce_shorter_than_debounce_gives_no_change);
	RUN_TEST(test_invert_is_applied_before_debounce);
	RUN_TEST(test_debounce_handles_counter_wrap);

	return UNITY_END();
}
