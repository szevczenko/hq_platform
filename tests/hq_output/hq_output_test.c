#include <stdbool.h>
#include <stdint.h>

#include "hal_posix_inspect.h"
#include "hq_output.h"
#include "unity.h"

static hq_output_status_t init_gpio(hq_output_t *out, hal_pin_t pin, bool invert)
{
	const hq_output_config_t config = {
		.kind = HQ_OUTPUT_KIND_GPIO,
		.pin = pin,
		.frequency_hz = 0u,
		.invert = invert,
	};

	return hq_output_init(out, &config);
}

static hq_output_status_t init_pwm(hq_output_t *out, hal_pin_t pin, bool invert)
{
	const hq_output_config_t config = {
		.kind = HQ_OUTPUT_KIND_PWM,
		.pin = pin,
		.frequency_hz = 2000u,
		.invert = invert,
	};

	return hq_output_init(out, &config);
}

static void assert_gpio_raw(hal_pin_t pin, int expected)
{
	int raw = -1;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_gpio_get_raw_state(pin, &raw));
	TEST_ASSERT_EQUAL_INT(expected, raw);
}

static void assert_pwm_duty(hal_pin_t pin, float expected)
{
	float duty = -1.0f;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_pwm_get_duty(pin, &duty));
	TEST_ASSERT_EQUAL_FLOAT(expected, duty);
}

static void test_gpio_set_controls_raw_output(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&out, 20u, false));
	assert_gpio_raw(20u, 0);
	TEST_ASSERT_EQUAL_UINT(HQ_OUTPUT_DEFAULT_LEVEL, out.level);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, true, 100u));
	assert_gpio_raw(20u, 1);
	TEST_ASSERT_TRUE(out.on);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, false, 0u));
	assert_gpio_raw(20u, 0);
	TEST_ASSERT_FALSE(out.on);
}

static void test_pwm_set_controls_duty_and_retains_level(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;
	uint32_t frequency = 0u;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_pwm(&out, 21u, false));
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_pwm_get_frequency(21u, &frequency));
	TEST_ASSERT_EQUAL_UINT(2000u, frequency);
	assert_pwm_duty(21u, 0.0f);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, true, 40u));
	assert_pwm_duty(21u, 40.0f);
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, false, 40u));
	assert_pwm_duty(21u, 0.0f);
	TEST_ASSERT_EQUAL_UINT(40u, out.level);
	TEST_ASSERT_FALSE(out.on);
}

static void test_gpio_invert_immediately_reapplies_state(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&out, 22u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, true, 100u));
	assert_gpio_raw(22u, 1);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set_invert(&out, true));
	assert_gpio_raw(22u, 0);
	TEST_ASSERT_TRUE(out.on);
	TEST_ASSERT_TRUE(out.config.invert);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set_invert(&out, false));
	assert_gpio_raw(22u, 1);
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, false, 100u));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set_invert(&out, true));
	assert_gpio_raw(22u, 1);
	TEST_ASSERT_FALSE(out.on);
}

static void test_pwm_invert_complements_duty(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;
	int raw = -1;
	bool generating = false;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_pwm(&out, 23u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, true, 25u));
	assert_pwm_duty(23u, 25.0f);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set_invert(&out, true));
	assert_pwm_duty(23u, 75.0f);
	TEST_ASSERT_TRUE(out.on);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, false, 25u));
	assert_pwm_duty(23u, 100.0f);
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_pwm_get_output_state(23u, &raw, &generating));
	TEST_ASSERT_EQUAL_INT(1, raw);
	TEST_ASSERT_TRUE(generating);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set_invert(&out, false));
	assert_pwm_duty(23u, 0.0f);
}

static void test_gpio_pulse_ends_on_poll(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&out, 24u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, false, 80u));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_pulse(&out, 50u, 1000u));
	assert_gpio_raw(24u, 1);
	TEST_ASSERT_TRUE(out.pulse_active);

	hq_output_poll(&out, 1049u);
	assert_gpio_raw(24u, 1);
	TEST_ASSERT_TRUE(out.on);

	hq_output_poll(&out, 1050u);
	assert_gpio_raw(24u, 0);
	TEST_ASSERT_FALSE(out.on);
	TEST_ASSERT_FALSE(out.pulse_active);
	TEST_ASSERT_EQUAL_UINT(80u, out.level);
}

static void test_pwm_pulse_uses_current_level_and_ends_on_poll(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_pwm(&out, 25u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, false, 30u));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_pulse(&out, 20u, 500u));
	assert_pwm_duty(25u, 30.0f);

	hq_output_poll(&out, 519u);
	assert_pwm_duty(25u, 30.0f);
	hq_output_poll(&out, 520u);
	assert_pwm_duty(25u, 0.0f);
	TEST_ASSERT_FALSE(out.on);
	TEST_ASSERT_FALSE(out.pulse_active);
}

static void test_pulse_handles_counter_wrap(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;
	const uint32_t started = UINT32_MAX - 5u;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&out, 26u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_pulse(&out, 20u, started));

	hq_output_poll(&out, started + 19u);
	assert_gpio_raw(26u, 1);
	hq_output_poll(&out, started + 20u);
	assert_gpio_raw(26u, 0);
	TEST_ASSERT_FALSE(out.pulse_active);
}

static void test_manual_set_cancels_pulse(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&out, 27u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_pulse(&out, 10u, 100u));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, true, 100u));
	TEST_ASSERT_FALSE(out.pulse_active);

	hq_output_poll(&out, 110u);
	assert_gpio_raw(27u, 1);
	TEST_ASSERT_TRUE(out.on);
}

static void assert_pwm_raw(hq_output_pin_t pin, int expected)
{
	int raw = -1;
	bool generating = false;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_pwm_get_output_state(
					      pin, &raw, &generating));
	TEST_ASSERT_EQUAL_INT(expected, raw);
}

static void test_init_inverted_leaves_output_inactive(void)
{
	hq_output_t gpio = HQ_OUTPUT_INITIALIZER;
	hq_output_t pwm = HQ_OUTPUT_INITIALIZER;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&gpio, 29u, true));
	assert_gpio_raw(29u, 1);
	TEST_ASSERT_FALSE(gpio.on);

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_pwm(&pwm, 30u, true));
	/* The driver is opened active-low, so duty 0 is a high line. */
	assert_pwm_duty(30u, 0.0f);
	assert_pwm_raw(30u, 1);
	TEST_ASSERT_FALSE(pwm.on);
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&pwm, true, 100u));
	assert_pwm_raw(30u, 0);
}

static void test_invalid_arguments_leave_output_unchanged(void)
{
	hq_output_t out = HQ_OUTPUT_INITIALIZER;
	hq_output_config_t config = {
		.kind = HQ_OUTPUT_KIND_PWM,
		.pin = 28u,
		.frequency_hz = 0u,
		.invert = false,
	};

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_INVALID_ARGUMENT,
			      hq_output_init(NULL, &config));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_INVALID_ARGUMENT,
			      hq_output_init(&out, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_INVALID_ARGUMENT,
			      hq_output_init(&out, &config));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_NOT_INITIALIZED,
			      hq_output_set(&out, true, 100u));

	config.kind = HQ_OUTPUT_KIND_GPIO;
	config.pin = HQ_OUTPUT_PIN_NONE;
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_INVALID_PIN, hq_output_init(&out, &config));

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, init_gpio(&out, 28u, false));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_set(&out, true, 100u));
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_OUT_OF_RANGE,
			      hq_output_set(&out, false, 101u));
	assert_gpio_raw(28u, 1);
	TEST_ASSERT_TRUE(out.on);
	TEST_ASSERT_EQUAL_UINT(100u, out.level);
	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_ERR_INVALID_ARGUMENT,
			      hq_output_pulse(&out, 0u, 10u));
}

void setUp(void)
{
}

void tearDown(void)
{
}

/* Inverted: the pin is active low, so the only allowed level is high. */
static void assert_never_driven_active(const hal_posix_pin_events_t *events)
{
	size_t index;

	TEST_ASSERT_TRUE(events->count >= 2u);
	TEST_ASSERT_EQUAL_INT(HAL_POSIX_PIN_LEVEL, events->events[0].kind);
	for (index = 0; index < events->count; index++) {
		TEST_ASSERT_EQUAL_INT(1, events->events[index].raw_level);
	}
}

static void test_inverted_gpio_is_never_active_during_init(void)
{
	const hq_output_config_t config = {
		.kind = HQ_OUTPUT_KIND_GPIO, .pin = 40u, .invert = true,
	};
	hq_output_t out = HQ_OUTPUT_INITIALIZER;
	hal_posix_pin_events_t events;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_init(&out, &config));
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_gpio_get_events(config.pin, &events));
	assert_never_driven_active(&events);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_gpio_deinit(config.pin));
}

static void test_inverted_pwm_is_never_active_during_init(void)
{
	const hq_output_config_t config = {
		.kind = HQ_OUTPUT_KIND_PWM, .pin = 41u, .frequency_hz = 1000u,
		.invert = true,
	};
	hq_output_t out = HQ_OUTPUT_INITIALIZER;
	hal_posix_pin_events_t events;

	TEST_ASSERT_EQUAL_INT(HQ_OUTPUT_OK, hq_output_init(&out, &config));
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_pwm_get_events(config.pin, &events));
	assert_never_driven_active(&events);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_pwm_deinit(config.pin));
}

int main(void)
{
	UNITY_BEGIN();

	RUN_TEST(test_gpio_set_controls_raw_output);
	RUN_TEST(test_pwm_set_controls_duty_and_retains_level);
	RUN_TEST(test_gpio_invert_immediately_reapplies_state);
	RUN_TEST(test_pwm_invert_complements_duty);
	RUN_TEST(test_gpio_pulse_ends_on_poll);
	RUN_TEST(test_pwm_pulse_uses_current_level_and_ends_on_poll);
	RUN_TEST(test_pulse_handles_counter_wrap);
	RUN_TEST(test_manual_set_cancels_pulse);
	RUN_TEST(test_init_inverted_leaves_output_inactive);
	RUN_TEST(test_inverted_gpio_is_never_active_during_init);
	RUN_TEST(test_inverted_pwm_is_never_active_during_init);
	RUN_TEST(test_invalid_arguments_leave_output_unchanged);

	return UNITY_END();
}
