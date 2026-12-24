#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"

#include "er_device.h"
#include "hal_posix_inspect.h"
#include "hq_entity_mqtt.h"
#include "integration_stub.h"
#include "unity.h"

#define OUTPUT_PIN 2u
#define HEARTBEAT_TIMEOUT_MS 40u

static er_device_t s_device;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_MULTI_IO_STATE_COUNT +
		  HQ_CONTRACT_ER_MULTI_IO_PARAMETER_COUNT];
static uint32_t s_now_ms;

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "out1", .pin = OUTPUT_PIN },
	{ .entity_id = "out2", .pin = 3u },
	{ .entity_id = "out3", .pin = 4u },
	{ .entity_id = "out4", .pin = 5u },
	{ .entity_id = "in1", .pin = 10u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = 11u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in3", .pin = 12u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in4", .pin = 13u, .pull = HAL_GPIO_PULL_DOWN },
};

static void on_controller_heartbeat(uint32_t seq, void *user)
{
	er_device_on_controller_heartbeat(user, seq);
}

static int mqtt_start(hq_entity_t *dev, void *context)
{
	hq_integration_result_t result = hq_entity_mqtt_start(dev);

	if (result == HQ_INTEGRATION_OK) {
		result = hq_entity_mqtt_set_heartbeat_observer(
			dev, on_controller_heartbeat, context);
		if (result != HQ_INTEGRATION_OK) {
			hq_entity_mqtt_stop(dev);
		}
	}
	return result;
}

static int mqtt_step(hq_entity_t *dev, uint32_t now_ms, void *context)
{
	(void)context;
	return hq_entity_mqtt_step(dev, now_ms);
}

static void mqtt_stop(hq_entity_t *dev, void *context)
{
	(void)context;
	hq_entity_mqtt_stop(dev);
}

static const er_device_integration_t s_integration = {
	.context = &s_device,
	.start = mqtt_start,
	.step = mqtt_step,
	.stop = mqtt_stop,
};

static uint32_t fake_now_ms(void *context)
{
	(void)context;
	return s_now_ms;
}

static int output_raw_level(void)
{
	int raw_level = -1;

	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_gpio_get_raw_state(OUTPUT_PIN, &raw_level));
	return raw_level;
}

void setUp(void)
{
	er_device_config_t config;

	integration_stub_reset();
	memset(&s_device, 0, sizeof(s_device));
	memset(s_storage, 0, sizeof(s_storage));
	s_now_ms = 0u;
	memset(&config, 0, sizeof(config));
	config.contract = &hq_contract_er_multi_io_entity_table;
	config.storage = s_storage;
	config.storage_capacity = sizeof(s_storage) / sizeof(s_storage[0]);
	config.channels = s_channels;
	config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	config.heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS;
	config.now_ms = fake_now_ms;
	config.integration = &s_integration;
	TEST_ASSERT_TRUE(er_device_init(&s_device, &config));
}

void tearDown(void)
{
	er_device_deinit(&s_device);
}

static void test_command_drives_output_pin(void)
{
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out1.set",
						 "{\"on\":true,\"level\":80}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out1.set", "{\"on\":false}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_heartbeat_loss_while_active_enters_failsafe(void)
{
	integration_stub_deliver_heartbeat(1u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out1.set", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());

	s_now_ms = HEARTBEAT_TIMEOUT_MS + 1u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_heartbeat_recovery_rearms_failsafe(void)
{
	integration_stub_deliver_heartbeat(1u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out1.set", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());

	s_now_ms = HEARTBEAT_TIMEOUT_MS + 1u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());

	integration_stub_deliver_heartbeat(2u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out1.set", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());

	s_now_ms += HEARTBEAT_TIMEOUT_MS + 1u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_heartbeat_loss_while_inactive_does_not_enter_failsafe(void)
{
	integration_stub_deliver_heartbeat(1u);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_game_active(&s_device.dev, false));
	s_now_ms = HEARTBEAT_TIMEOUT_MS * 4u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_FALSE(hq_liveness_is_timed_out(&s_device.liveness));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_command_drives_output_pin);
	RUN_TEST(test_heartbeat_loss_while_active_enters_failsafe);
	RUN_TEST(test_heartbeat_recovery_rearms_failsafe);
	RUN_TEST(test_heartbeat_loss_while_inactive_does_not_enter_failsafe);
	return UNITY_END();
}
