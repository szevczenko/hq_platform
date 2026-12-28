/* End-to-end entity path: generated CANopen node, CAN gateway and MQTT stub. */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_gateway.h"
#include "hq_contract_er_multi_io.h"
#include "hq_contract_er_multi_io_canopen.h"

#include "er_device.h"
#include "er_gateway.h"
#include "er_gateway_defaults.h"
#include "hal_posix_can.h"
#include "hal_posix_inspect.h"
#include "hq_can_gateway_table.h"
#include "hq_entity_canopen.h"
#include "integration_stub.h"
#include "osal_task.h"
#include "unity.h"

#define BUS "loop:escape_room_entity"
#define NODE_ID HQ_CONTRACT_ER_MULTI_IO_CANOPEN_DEFAULT_NODE_ID
#define SECOND_NODE_ID 2u
#define SERIAL_NUMBER 0x1234abcdu
#define CHILD_ID "node-1234abcd"
#define GM_HEARTBEAT_ID (ER_ID_HEARTBEAT_BASE + ER_GM_NODE_ID)
#define OUTPUT_PIN 2u
#define INPUT_PIN 10u
#define STEP_MS 2u
#define HEARTBEAT_TIMEOUT_MS 1000u
#define NODE_TIMEOUT_MS 700u
#define GM_TIMEOUT_MS 40u
#define CAN_HEARTBEAT_PERIOD_MS 5u
#define WAIT_TIMEOUT_MS 2000u
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

typedef struct {
	hq_entity_canopen_config_t adapter;
	atomic_bool heartbeat_pending;
} canopen_context_t;

static hq_can_t s_node_can;
static hq_can_t s_gateway_can;
static hq_can_consumer_t s_heartbeat_consumer;
static er_device_t s_node;
static canopen_context_t s_canopen;
static er_gateway_t s_gateway;
static hq_entity_t s_gateway_entity;
static hq_entity_value_t
	s_node_storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT];
static hq_entity_value_t
	s_gateway_storage[HQ_CONTRACT_ER_GATEWAY_STORAGE_COUNT];
static atomic_uint s_now_ms;
static bool s_node_running;
static bool s_gateway_running;
static bool s_auto_heartbeat;
static uint32_t s_heartbeat_seq;
static unsigned int s_node_id = NODE_ID;
static uint32_t s_clock_start;

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "out1", .pin = OUTPUT_PIN },
	{ .entity_id = "out2", .pin = 3u },
	{ .entity_id = "out3", .pin = 4u },
	{ .entity_id = "out4", .pin = 5u },
	{ .entity_id = "in1", .pin = INPUT_PIN, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = 11u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in3", .pin = 12u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in4", .pin = 13u, .pull = HAL_GPIO_PULL_DOWN },
};

static uint32_t fake_now_ms(void *context)
{
	(void)context;
	return atomic_load(&s_now_ms);
}

static void start_can(hq_can_t *can, hal_can_controller_t controller)
{
	hq_can_config_t config;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(controller, BUS));
	hq_can_config_default(&config, controller);
	config.rx_poll_ms = 1u;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(can, &config));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(can));
}

static int canopen_start(hq_entity_t *dev, void *context)
{
	canopen_context_t *canopen = context;

	return hq_entity_canopen_start(dev, &canopen->adapter);
}

static int canopen_step(hq_entity_t *dev, uint32_t now_ms, void *context)
{
	(void)context;
	return hq_entity_canopen_step(dev, now_ms);
}

static void canopen_stop(hq_entity_t *dev, void *context)
{
	(void)context;
	hq_entity_canopen_stop(dev);
}

static bool take_heartbeat(void *context)
{
	canopen_context_t *canopen = context;

	return atomic_exchange(&canopen->heartbeat_pending, false);
}

static const er_device_integration_t s_integration = {
	.context = &s_canopen,
	.start = canopen_start,
	.step = canopen_step,
	.stop = canopen_stop,
	.take_heartbeat = take_heartbeat,
};

static void on_heartbeat_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user)
{
	canopen_context_t *canopen = user;

	(void)can;
	if (!frame->extended && !frame->remote && frame->id == GM_HEARTBEAT_ID &&
	    frame->len >= 1u && frame->data[0] == ER_NMT_OPERATIONAL) {
		atomic_store(&canopen->heartbeat_pending, true);
	}
}

static void init_node(void)
{
	er_device_config_t device_config;

	s_canopen.adapter.can = &s_node_can;
	s_canopen.adapter.node_id = (uint8_t)s_node_id;
	s_canopen.adapter.vendor_id = HQ_CONTRACT_ER_MULTI_IO_CANOPEN_VENDOR_ID;
	s_canopen.adapter.product_code =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PRODUCT_CODE;
	s_canopen.adapter.contract_rev = HQ_CONTRACT_ER_MULTI_IO_REV_U32;
	s_canopen.adapter.serial_number = SERIAL_NUMBER;
	memset(&device_config, 0, sizeof(device_config));
	device_config.contract = &hq_contract_er_multi_io_entity_table;
	device_config.storage = s_node_storage;
	device_config.storage_capacity = ARRAY_SIZE(s_node_storage);
	device_config.channels = s_channels;
	device_config.channel_count = ARRAY_SIZE(s_channels);
	device_config.heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS;
	device_config.now_ms = fake_now_ms;
	device_config.integration = &s_integration;
	TEST_ASSERT_TRUE(er_device_init(&s_node, &device_config));
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_gpio_set_input_raw_level(INPUT_PIN, 0));
}

/* What the application sets besides timing, which keeps the defaults. */
static er_gateway_config_t gateway_base_config(void)
{
	er_gateway_config_t config;

	memset(&config, 0, sizeof(config));
	config.can = &s_gateway_can;
	config.node_device_prefix = "node";
	config.devices = hq_can_gateway_table;
	config.device_count = HQ_CAN_GATEWAY_TABLE_COUNT;
	config.entity_device = &s_gateway_entity;
	config.fw_version = "test";
	config.now_ms = fake_now_ms;
	return config;
}

void setUp(void)
{
	er_gateway_config_t gateway_config;
	hal_can_filter_t heartbeat_filter = {
		.id = GM_HEARTBEAT_ID,
		.mask = 0x7ffu,
		.extended = false,
	};

	s_node_id = NODE_ID;
	integration_stub_reset();
	memset(&s_node_can, 0, sizeof(s_node_can));
	memset(&s_gateway_can, 0, sizeof(s_gateway_can));
	memset(&s_node, 0, sizeof(s_node));
	memset(&s_canopen, 0, sizeof(s_canopen));
	memset(&s_gateway, 0, sizeof(s_gateway));
	memset(&s_gateway_entity, 0, sizeof(s_gateway_entity));
	memset(s_node_storage, 0, sizeof(s_node_storage));
	memset(s_gateway_storage, 0, sizeof(s_gateway_storage));
	atomic_init(&s_now_ms, s_clock_start);
	atomic_init(&s_canopen.heartbeat_pending, false);
	s_heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
	s_node_running = true;
	s_gateway_running = true;
	s_auto_heartbeat = false;
	s_heartbeat_seq = 0u;
	start_can(&s_node_can, 0u);
	start_can(&s_gateway_can, 1u);
	TEST_ASSERT_EQUAL_INT(
		HQ_CAN_OK,
		hq_can_subscribe(&s_node_can, &heartbeat_filter, on_heartbeat_frame,
				 &s_canopen, &s_heartbeat_consumer));

	TEST_ASSERT_EQUAL_INT(
		HQ_ENTITY_OK,
		hq_entity_init(&s_gateway_entity, &hq_contract_er_gateway_entity_table,
			       s_gateway_storage, ARRAY_SIZE(s_gateway_storage)));
	gateway_config = gateway_base_config();
	gateway_config.heartbeat_period_ms = CAN_HEARTBEAT_PERIOD_MS;
	gateway_config.sdo_timeout_ms = 20u;
	gateway_config.gm_timeout_ms = GM_TIMEOUT_MS;
	gateway_config.node_timeout_ms = NODE_TIMEOUT_MS;
	TEST_ASSERT_TRUE(er_gateway_init(&s_gateway, &gateway_config));

	init_node();
}

void tearDown(void)
{
	s_auto_heartbeat = false;
	s_node_running = false;
	s_gateway_running = false;
	er_gateway_deinit(&s_gateway);
	er_device_deinit(&s_node);
	if (s_heartbeat_consumer != HQ_CAN_CONSUMER_INVALID) {
		(void)hq_can_unsubscribe(&s_node_can, s_heartbeat_consumer);
	}
	(void)hq_can_deinit(&s_gateway_can);
	(void)hq_can_deinit(&s_node_can);
	memset(&s_gateway_entity, 0, sizeof(s_gateway_entity));
}

static void pump(unsigned int duration_ms)
{
	unsigned int elapsed;

	for (elapsed = 0u; elapsed < duration_ms; elapsed += STEP_MS) {
		atomic_fetch_add(&s_now_ms, STEP_MS);
		if (s_auto_heartbeat && s_gateway_running) {
			integration_stub_deliver_heartbeat(++s_heartbeat_seq);
		}
		if (s_node_running) {
			(void)er_device_step(&s_node);
		}
		if (s_gateway_running) {
			er_gateway_step(&s_gateway);
		}
		(void)osal_task_delay_ms(STEP_MS);
	}
}

static bool wait_for(bool (*done)(void), unsigned int timeout_ms)
{
	unsigned int elapsed;

	for (elapsed = 0u; elapsed < timeout_ms; elapsed += STEP_MS) {
		if (done()) {
			return true;
		}
		pump(STEP_MS);
	}
	return done();
}

static hq_integration_stub_child_t *child(void)
{
	return integration_stub_find_child(CHILD_ID);
}

static bool child_present(void)
{
	return child() != NULL;
}

static bool child_ready(void)
{
	er_gateway_node_t *node =
		er_gateway_find_node(&s_gateway, (uint8_t)s_node_id);

	return node != NULL && atomic_load(&node->child_ready) &&
	       node->child_initial_sdo_done;
}

static bool child_online(void)
{
	hq_integration_stub_child_t *item = child();

	return item != NULL && item->online;
}

static bool child_offline(void)
{
	hq_integration_stub_child_t *item = child();

	return item != NULL && item->online_updates >= 2u && !item->online;
}

static bool initial_state_published(void)
{
	return hq_integration_stub.child_state_count > 0u;
}

static bool find_child_state(const char *needle)
{
	size_t index;

	for (index = 0u; index < hq_integration_stub.child_state_count; index++) {
		if (strcmp(hq_integration_stub.child_state_ids[index], CHILD_ID) == 0 &&
		    strstr(hq_integration_stub.child_states[index], needle) != NULL) {
			return true;
		}
	}
	return false;
}

static bool input_state_published(void)
{
	return find_child_state("\"in1\":{\"active\":true}");
}

static bool output_state_published(void)
{
	return find_child_state("\"out1\":{\"on\":true,\"level\":80}");
}

static bool output_on(void)
{
	bool on = false;

	return hq_entity_get_bool(&s_node.dev, "out1", "on", &on) == HQ_ENTITY_OK &&
	       on;
}

static bool command_result_received(void)
{
	return hq_integration_stub.result_count > 0u;
}

static bool node_game_active(void)
{
	return hq_entity_is_game_active(&s_node.dev);
}

static bool node_failsafe_cleared(void)
{
	return !hq_entity_is_failsafe(&s_node.dev);
}

static void discover_node(void)
{
	TEST_ASSERT_TRUE(wait_for(child_present, WAIT_TIMEOUT_MS));
	TEST_ASSERT_TRUE(wait_for(child_ready, WAIT_TIMEOUT_MS));
	TEST_ASSERT_TRUE(wait_for(initial_state_published, WAIT_TIMEOUT_MS));
	TEST_ASSERT_TRUE(wait_for(child_online, WAIT_TIMEOUT_MS));
}

static void turn_output_on(void)
{
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(
			CHILD_ID, "out1.set", "{\"on\":true,\"level\":80}"));
	TEST_ASSERT_TRUE(wait_for(output_on, WAIT_TIMEOUT_MS));
	TEST_ASSERT_TRUE(wait_for(command_result_received, WAIT_TIMEOUT_MS));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
}

static void activate_game(void)
{
	hq_entity_command_result_t result;
	hq_entity_value_t active = {
		.id = "active", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_gateway_entity, "game", &active, 1u,
						 &result));
	TEST_ASSERT_TRUE(wait_for(node_game_active, WAIT_TIMEOUT_MS));
}

static int output_raw_level(void)
{
	int raw_level = -1;

	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_gpio_get_raw_state(OUTPUT_PIN, &raw_level));
	return raw_level;
}

static void test_node_state_reaches_gateway_and_mqtt(void)
{
	bool active = false;

	discover_node();
	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_gpio_set_input_raw_level(INPUT_PIN, 1));
	TEST_ASSERT_TRUE(wait_for(input_state_published, WAIT_TIMEOUT_MS));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&s_node.dev, "in1", "active", &active));
	TEST_ASSERT_TRUE(active);
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, child()->id);
}

static void test_mqtt_command_changes_node_state(void)
{
	hq_entity_value_t level = { 0 };

	discover_node();
	turn_output_on();
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&s_node.dev, "out1", "level", &level));
	TEST_ASSERT_EQUAL_UINT32(80u, level.as.uint_value);
	TEST_ASSERT_TRUE(wait_for(output_state_published, WAIT_TIMEOUT_MS));
}

static void test_heartbeat_loss_triggers_node_failsafe(void)
{
	discover_node();
	turn_output_on();
	s_auto_heartbeat = true;
	activate_game();
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_node.dev));
	pump(HEARTBEAT_TIMEOUT_MS * 2u);
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_node.dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_node.dev));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());

	s_auto_heartbeat = false;
	s_gateway_running = false;
	pump(HEARTBEAT_TIMEOUT_MS + 100u);
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_node.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_node.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());

	/* The forwarded heartbeat returns: the latch clears, nothing moves. */
	s_gateway_running = true;
	s_auto_heartbeat = true;
	TEST_ASSERT_TRUE(wait_for(node_failsafe_cleared, WAIT_TIMEOUT_MS));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_node.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_inactive_node_never_times_out(void)
{
	discover_node();
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_node.dev));
	TEST_ASSERT_FALSE(s_gateway.heartbeat_sent);
	pump(HEARTBEAT_TIMEOUT_MS * 2u);
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_node.dev));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_node.dev));
	TEST_ASSERT_FALSE(hq_liveness_is_timed_out(&s_node.liveness));
}

static void test_gateway_forwards_heartbeat_only_with_game_master(void)
{
	uint32_t last;

	discover_node();
	TEST_ASSERT_FALSE(s_gateway.heartbeat_sent);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.heartbeat_registrations);
	integration_stub_deliver_heartbeat(++s_heartbeat_seq);
	pump(CAN_HEARTBEAT_PERIOD_MS * 2u);
	TEST_ASSERT_TRUE(s_gateway.heartbeat_sent);

	pump(GM_TIMEOUT_MS + STEP_MS);
	last = s_gateway.last_heartbeat_ms;
	pump(GM_TIMEOUT_MS * 2u);
	TEST_ASSERT_EQUAL_UINT32(last, s_gateway.last_heartbeat_ms);
	integration_stub_deliver_heartbeat(++s_heartbeat_seq);
	pump(CAN_HEARTBEAT_PERIOD_MS * 2u);
	TEST_ASSERT_NOT_EQUAL_UINT32(last, s_gateway.last_heartbeat_ms);
}

static void test_default_gateway_ends_the_game_when_the_controller_is_lost(void)
{
	er_gateway_config_t config;
	uint32_t last;

	er_gateway_deinit(&s_gateway);
	memset(&s_gateway, 0, sizeof(s_gateway));
	config = gateway_base_config();
	config.gm_timeout_ms = ER_GATEWAY_DEFAULT_GM_TIMEOUT_MS;
	TEST_ASSERT_TRUE(er_gateway_init(&s_gateway, &config));

	discover_node();
	turn_output_on();
	s_auto_heartbeat = true;
	activate_game();
	pump(HEARTBEAT_TIMEOUT_MS * 2u);
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_node.dev));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());

	/* Only the controller stops; the gateway keeps running. */
	s_auto_heartbeat = false;
	pump(ER_GATEWAY_DEFAULT_GM_TIMEOUT_MS + HEARTBEAT_TIMEOUT_MS + 100u);
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_node.dev));
	/* The game stays active so a returning heartbeat can clear the latch. */
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_node.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
	last = s_gateway.last_heartbeat_ms;
	pump(CAN_HEARTBEAT_PERIOD_MS * 100u);
	TEST_ASSERT_EQUAL_UINT32(last, s_gateway.last_heartbeat_ms);
}

static void test_offline_node_is_reported(void)
{
	unsigned int updates;

	discover_node();
	updates = child()->online_updates;
	s_node_running = false;
	TEST_ASSERT_TRUE(wait_for(child_offline, NODE_TIMEOUT_MS + 100u));
	TEST_ASSERT_FALSE(child()->online);
	TEST_ASSERT_TRUE(child()->online_updates > updates);
}

static void restart_node_with_id(unsigned int node_id)
{
	er_device_deinit(&s_node);
	memset(&s_node, 0, sizeof(s_node));
	memset(&s_canopen, 0, sizeof(s_canopen));
	memset(s_node_storage, 0, sizeof(s_node_storage));
	atomic_init(&s_canopen.heartbeat_pending, false);
	s_node_id = node_id;
	init_node();
}

static void test_two_node_ids_from_one_dictionary_reach_the_right_child(void)
{
	unsigned int id;

	for (id = NODE_ID; id <= SECOND_NODE_ID; id++) {
		if (id != NODE_ID) {
			tearDown();
			setUp();
			restart_node_with_id(id);
		}
		discover_node();
		TEST_ASSERT_TRUE(er_gateway_find_node(&s_gateway, (uint8_t)id)->child_ready);
		if (id != NODE_ID) {
			TEST_ASSERT_NULL(er_gateway_find_node(&s_gateway, NODE_ID));
		}
		TEST_ASSERT_EQUAL_UINT(id, er_gateway_find_node(&s_gateway, (uint8_t)id)->node_id);
		TEST_ASSERT_EQUAL_UINT(
			HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PRODUCT_CODE,
			er_gateway_find_node(&s_gateway, (uint8_t)id)->product_code);
		TEST_ASSERT_EQUAL_INT(HAL_OK,
				      hal_posix_gpio_set_input_raw_level(INPUT_PIN, 1));
		TEST_ASSERT_TRUE(wait_for(input_state_published, WAIT_TIMEOUT_MS));
		turn_output_on();
		TEST_ASSERT_TRUE(wait_for(output_state_published, WAIT_TIMEOUT_MS));
		TEST_ASSERT_EQUAL_STRING(CHILD_ID, child()->id);
	}
}

static bool two_results(void)
{
	return hq_integration_stub.result_count == 2u;
}

static void test_clock_wrap_gives_no_false_offline(void)
{
	/* The 32-bit clock wraps about 2 s into the test. */
	tearDown();
	s_clock_start = 0xFFFFF800u;
	setUp();
	s_clock_start = 0u;
	s_auto_heartbeat = true;
	discover_node();
	pump(4000u);
	/* The clock did wrap. */
	TEST_ASSERT_LESS_THAN_UINT32(0x80000000u, atomic_load(&s_now_ms));
	TEST_ASSERT_TRUE(child()->online);
	TEST_ASSERT_EQUAL_UINT(1u, child()->online_updates);
	/* The CAN heartbeat is still forwarded on this side of the wrap. */
	TEST_ASSERT_LESS_OR_EQUAL_UINT32(
		CAN_HEARTBEAT_PERIOD_MS * 2u,
		atomic_load(&s_now_ms) - s_gateway.last_heartbeat_ms);
}

static void test_commands_are_applied_in_order_across_steps(void)
{
	bool was_on = false;
	unsigned int elapsed;

	discover_node();
	/* Both are queued before the gateway steps once. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(
			CHILD_ID, "out1.set", "{\"on\":true,\"level\":80}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.set",
						       "{\"on\":false}"));
	for (elapsed = 0u; elapsed < WAIT_TIMEOUT_MS && !two_results();
	     elapsed += STEP_MS) {
		pump(STEP_MS);
		was_on = was_on || output_raw_level() == 1;
	}
	TEST_ASSERT_TRUE(two_results());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[1]);
	/* On first, then off: not the other way round and not coalesced. */
	TEST_ASSERT_TRUE(was_on);
	pump(50u);
	TEST_ASSERT_FALSE(output_on());
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_output_with_failsafe_hold_keeps_its_state(void)
{
	discover_node();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(
			CHILD_ID, "configure",
			"{\"entity\":\"out1\",\"id\":\"failsafe\",\"value\":\"hold\"}"));
	TEST_ASSERT_TRUE(wait_for(command_result_received, WAIT_TIMEOUT_MS));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(
			CHILD_ID, "out1.set", "{\"on\":true,\"level\":80}"));
	TEST_ASSERT_TRUE(wait_for(two_results, WAIT_TIMEOUT_MS));
	TEST_ASSERT_TRUE(wait_for(output_on, WAIT_TIMEOUT_MS));
	s_auto_heartbeat = true;
	activate_game();
	s_auto_heartbeat = false;
	s_gateway_running = false;
	pump(HEARTBEAT_TIMEOUT_MS + 100u);
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_node.dev));
	TEST_ASSERT_TRUE(output_on());
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
}

static void test_unknown_or_foreign_messages_are_ignored(void)
{
	discover_node();
	/* A device the gateway does not have is left to someone else. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_UNHANDLED,
		integration_stub_deliver_child_command(
			"node-00000063", "out1.set", "{\"on\":true}"));
	/* A command the node does not have is refused. */
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_REJECTED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.explode",
						       "{}"));
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"unknown_command\"}",
				 hq_integration_stub.callback_response);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_REJECTED,
		integration_stub_deliver_child_command(
			CHILD_ID, "out1.set/extra", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"unknown_command\"}",
				 hq_integration_stub.callback_response);
	pump(100u);
	TEST_ASSERT_FALSE(output_on());
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_child_ids_are_matched_exactly(void)
{
	static const char *const foreign[] = {
		"+" CHILD_ID, "node-01234abcd", "node-1234ABCD",
		"node-1234abc", CHILD_ID "0", CHILD_ID "/",
	};
	size_t index;

	discover_node();
	for (index = 0u; index < ARRAY_SIZE(foreign); index++) {
		TEST_ASSERT_EQUAL_INT_MESSAGE(
			HQ_INTEGRATION_COMMAND_UNHANDLED,
			integration_stub_deliver_child_command(
				foreign[index], "out1.set", "{\"on\":true}"),
			foreign[index]);
	}
	turn_output_on();
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_node_state_reaches_gateway_and_mqtt);
	RUN_TEST(test_mqtt_command_changes_node_state);
	RUN_TEST(test_heartbeat_loss_triggers_node_failsafe);
	RUN_TEST(test_inactive_node_never_times_out);
	RUN_TEST(test_gateway_forwards_heartbeat_only_with_game_master);
	RUN_TEST(test_default_gateway_ends_the_game_when_the_controller_is_lost);
	RUN_TEST(test_offline_node_is_reported);
	RUN_TEST(test_two_node_ids_from_one_dictionary_reach_the_right_child);
	RUN_TEST(test_clock_wrap_gives_no_false_offline);
	RUN_TEST(test_commands_are_applied_in_order_across_steps);
	RUN_TEST(test_output_with_failsafe_hold_keeps_its_state);
	RUN_TEST(test_unknown_or_foreign_messages_are_ignored);
	RUN_TEST(test_child_ids_are_matched_exactly);
	return UNITY_END();
}
