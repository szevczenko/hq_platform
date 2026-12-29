#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"

#include "er_device.h"
#include "hal_posix_inspect.h"
#include "hq_entity_mqtt.h"
#include "hq_storage.h"
#include "osal_file.h"
#include "integration_stub.h"
#include "unity.h"

#define OUTPUT_PIN 2u
#define HEARTBEAT_TIMEOUT_MS 40u

static er_device_t s_device;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT];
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

static void start_device(const char *storage_dir)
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
	config.storage_dir = storage_dir;
	TEST_ASSERT_TRUE(er_device_init(&s_device, &config));
}

void setUp(void)
{
	start_device(NULL);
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

static void command(const char *name, const char *payload)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_DEFERRED,
			      integration_stub_deliver_command(name, payload));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
}

static void heartbeat(uint32_t seq)
{
	integration_stub_deliver_heartbeat(seq);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
}

static void lose_heartbeat(void)
{
	s_now_ms += HEARTBEAT_TIMEOUT_MS + 1u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
}

static void start_game_and_drive_output(void)
{
	command("game", "{\"active\":true}");
	heartbeat(1u);
	command("out1.set", "{\"on\":true}");
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
}

static void test_heartbeat_loss_while_active_enters_failsafe(void)
{
	start_game_and_drive_output();
	lose_heartbeat();
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_returning_heartbeat_clears_the_latch_and_moves_no_output(void)
{
	start_game_and_drive_output();
	lose_heartbeat();

	heartbeat(2u);
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());

	/* The watchdog supervises the recovered heartbeat again. */
	command("out1.set", "{\"on\":true}");
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
	lose_heartbeat();
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_heartbeat_while_not_active_changes_nothing(void)
{
	start_game_and_drive_output();
	lose_heartbeat();
	command("game", "{\"active\":false}");

	heartbeat(2u);
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_reset_clears_the_latch_and_supervision_restarts(void)
{
	start_game_and_drive_output();
	lose_heartbeat();

	command("reset", "{}");
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));

	/* Still no heartbeat: the latch is set again after the timeout. */
	lose_heartbeat();
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
}

static void test_heartbeat_never_makes_the_game_active(void)
{
	heartbeat(1u);
	heartbeat(2u);
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_device.dev));
	s_now_ms = HEARTBEAT_TIMEOUT_MS * 4u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_FALSE(hq_liveness_is_timed_out(&s_device.liveness));
}

static void configure(const char *id, const char *value)
{
	char json[96];

	(void)snprintf(json, sizeof(json),
		       "{\"entity\":\"out1\",\"id\":\"%s\",\"value\":\"%s\"}",
		       id, value);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_DEFERRED,
			      integration_stub_deliver_command("configure", json));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, er_device_step(&s_device));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	hq_integration_stub.result_count = 0u;
}

static void mount_fresh_storage(char *image, size_t capacity)
{
	(void)snprintf(image, capacity, "/tmp/er_device_test_%ld.littlefs",
		       (long)getpid());
	(void)unlink(image);
	TEST_ASSERT_TRUE(er_device_storage_start(image, "/littlefs"));
}

static void drop_storage(const char *image)
{
	TEST_ASSERT_EQUAL_INT(HQ_STORAGE_OK, hq_storage_deinit());
	(void)unlink(image);
}

static void assert_out1_parameters(const char *failsafe, bool invert)
{
	hq_entity_value_t value;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_device.dev, "out1",
						  "failsafe", &value));
	TEST_ASSERT_EQUAL_STRING(failsafe, value.as.string);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_device.dev, "out1",
						  "invert", &value));
	TEST_ASSERT_EQUAL_INT(invert, value.as.boolean);
}

static void test_first_boot_uses_contract_defaults(void)
{
	char image[64];

	er_device_deinit(&s_device);
	mount_fresh_storage(image, sizeof(image));
	start_device("er_node");

	assert_out1_parameters("off", false);
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());

	er_device_deinit(&s_device);
	drop_storage(image);
}

static void test_configured_parameters_survive_a_restart(void)
{
	char image[64];
	hal_posix_pin_events_t events;
	size_t index;

	er_device_deinit(&s_device);
	mount_fresh_storage(image, sizeof(image));
	start_device("er_node");
	configure("failsafe", "on");
	configure("invert", "true");
	er_device_deinit(&s_device);
	TEST_ASSERT_EQUAL_INT(HQ_STORAGE_OK, hq_storage_deinit());

	TEST_ASSERT_TRUE(er_device_storage_start(image, "/littlefs"));
	start_device("er_node");

	assert_out1_parameters("on", true);
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_gpio_get_events(OUTPUT_PIN, &events));
	TEST_ASSERT_TRUE(events.count > 0u);
	for (index = 0; index < events.count; index++) {
		TEST_ASSERT_EQUAL_INT(1, events.events[index].raw_level);
	}

	er_device_deinit(&s_device);
	drop_storage(image);
}

/* A value the contract no longer allows must not hide the ones after it. */
static void test_invalid_stored_value_keeps_the_other_parameters(void)
{
	static const uint8_t stale[] = { HQ_ENTITY_VALUE_ENUM, 'x' };
	char image[64];
	osal_file_id_t file;

	er_device_deinit(&s_device);
	mount_fresh_storage(image, sizeof(image));
	start_device("er_node");
	configure("invert", "true");
	er_device_deinit(&s_device);
	file = osal_open_create("er_node/out1.failsafe",
				OSAL_FILE_FLAG_CREATE | OSAL_FILE_FLAG_TRUNCATE,
				OSAL_WRITE_ONLY);
	TEST_ASSERT_TRUE(file >= 0);
	TEST_ASSERT_EQUAL_INT((int)sizeof(stale),
			      (int)osal_write(file, stale, sizeof(stale)));
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS, osal_close(file));

	start_device("er_node");

	assert_out1_parameters("off", true);
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());

	er_device_deinit(&s_device);
	drop_storage(image);
}

/* The store holds the longest string a contract can allow (max_length 255). */
static void test_longest_string_parameter_survives_a_restart(void)
{
	static const hq_entity_field_desc_t banner = {
		.id = "banner",
		.type = HQ_ENTITY_VALUE_STRING,
		.max_length = 255u,
	};
	static hq_entity_value_t
		storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT + 1u +
			HQ_ENTITY_STRING_SLOTS(256u)];
	hq_entity_device_desc_t contract = hq_contract_er_multi_io_entity_table;
	er_device_config_t config;
	hq_entity_value_t value = { .type = HQ_ENTITY_VALUE_STRING };
	char text[256];
	char image[64];

	er_device_deinit(&s_device);
	mount_fresh_storage(image, sizeof(image));
	memset(text, 'x', sizeof(text) - 1u);
	text[sizeof(text) - 1u] = '\0';
	contract.parameters = &banner;
	contract.parameter_count = 1u;
	memset(&config, 0, sizeof(config));
	config.contract = &contract;
	config.storage = storage;
	config.storage_capacity = sizeof(storage) / sizeof(storage[0]);
	config.channels = s_channels;
	config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	config.integration = &s_integration;
	config.storage_dir = "er_node";

	TEST_ASSERT_TRUE(er_device_init(&s_device, &config));
	value.as.string = text;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_set(&s_device.dev, NULL, "banner",
						  &value));
	er_device_deinit(&s_device);

	TEST_ASSERT_TRUE(er_device_init(&s_device, &config));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_device.dev, NULL, "banner",
						  &value));
	TEST_ASSERT_EQUAL_STRING(text, value.as.string);

	er_device_deinit(&s_device);
	drop_storage(image);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_command_drives_output_pin);
	RUN_TEST(test_heartbeat_loss_while_active_enters_failsafe);
	RUN_TEST(test_returning_heartbeat_clears_the_latch_and_moves_no_output);
	RUN_TEST(test_heartbeat_while_not_active_changes_nothing);
	RUN_TEST(test_reset_clears_the_latch_and_supervision_restarts);
	RUN_TEST(test_heartbeat_never_makes_the_game_active);
	RUN_TEST(test_first_boot_uses_contract_defaults);
	RUN_TEST(test_configured_parameters_survive_a_restart);
	RUN_TEST(test_invalid_stored_value_keeps_the_other_parameters);
	RUN_TEST(test_longest_string_parameter_survives_a_restart);
	return UNITY_END();
}
