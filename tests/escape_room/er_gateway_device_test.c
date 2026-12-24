#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_gateway.h"

#include "er_device.h"
#include "er_rfid_fake_posix.h"
#include "hq_entity_mqtt.h"
#include "integration_stub.h"
#include "unity.h"

static er_device_t s_device;
static er_rfid_fake_t s_fake;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_GATEWAY_STATE_COUNT +
		  HQ_CONTRACT_ER_GATEWAY_PARAMETER_COUNT];

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "rfid", .rfid_driver = &er_rfid_fake_driver,
	  .rfid_context = &s_fake },
	{ .entity_id = "in1", .pin = 10u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = 11u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "out1", .pin = 2u },
	{ .entity_id = "out2", .pin = 3u },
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

void setUp(void)
{
	integration_stub_reset();
	memset(&s_device, 0, sizeof(s_device));
	memset(&s_fake, 0, sizeof(s_fake));
	memset(s_storage, 0, sizeof(s_storage));
	(void)unsetenv("ER_RFID_UID");
}

void tearDown(void)
{
	er_device_deinit(&s_device);
	er_rfid_fake_deinit(&s_fake);
	(void)unsetenv("ER_RFID_UID");
}

static er_device_config_t device_config(const er_device_channel_t *channels)
{
	er_device_config_t config;

	memset(&config, 0, sizeof(config));
	config.contract = &hq_contract_er_gateway_entity_table;
	config.storage = s_storage;
	config.storage_capacity = sizeof(s_storage) / sizeof(s_storage[0]);
	config.channels = channels;
	config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	config.integration = &s_integration;
	return config;
}

static void test_gateway_rfid_and_output_are_attached(void)
{
	er_device_config_t config = device_config(s_channels);
	bool present = false;
	bool output_on = false;
	const char *uid = NULL;

	(void)setenv("ER_RFID_UID", "01aBff", 1);
	TEST_ASSERT_TRUE(er_rfid_fake_init(&s_fake, STDIN_FILENO));
	TEST_ASSERT_TRUE(er_device_init(&s_device, &config));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&s_device.dev, "rfid", "present",
						  &present));
	TEST_ASSERT_TRUE(present);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&s_device.dev, "rfid", "uid", &uid));
	TEST_ASSERT_EQUAL_STRING("01abff", uid);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.event_count);
	TEST_ASSERT_EQUAL_STRING("rfid", hq_integration_stub.event_entities[0]);
	TEST_ASSERT_EQUAL_STRING("tag_detected",
				 hq_integration_stub.event_names[0]);

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out1.set", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&s_device.dev, "out1", "on",
						  &output_on));
	TEST_ASSERT_TRUE(output_on);
}

static void test_rfid_channel_requires_a_driver(void)
{
	er_device_channel_t channels[sizeof(s_channels) / sizeof(s_channels[0])];
	er_device_config_t config;

	memcpy(channels, s_channels, sizeof(channels));
	channels[0].rfid_driver = NULL;
	config = device_config(channels);
	TEST_ASSERT_FALSE(er_device_init(&s_device, &config));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_gateway_rfid_and_output_are_attached);
	RUN_TEST(test_rfid_channel_requires_a_driver);
	return UNITY_END();
}
