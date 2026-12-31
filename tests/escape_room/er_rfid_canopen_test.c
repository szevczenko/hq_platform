/*
 * RFID uid end to end on the virtual bus: reader driver, entity blocks, the
 * generated object dictionary of the reader node, its TPDOs, the CAN gateway
 * and the MQTT stub.
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_gateway.h"
#include "hq_contract_er_rfid_node.h"
#include "hq_contract_er_rfid_node_canopen.h"

#include "er_device.h"
#include "er_gateway.h"
#include "hal_posix_can.h"
#include "hq_can_gateway_table.h"
#include "hq_entity_canopen.h"
#include "integration_stub.h"
#include "osal_task.h"
#include "unity.h"

#define BUS "loop:er_rfid_canopen"
#define NODE_ID HQ_CONTRACT_ER_RFID_NODE_CANOPEN_DEFAULT_NODE_ID
#define SERIAL_NUMBER 0x1234abcdu
#define BOOT_ID 0x0000b007u
#define EVENT_ID(seq) ",\"event_id\":\"" CHILD_ID "-0000b007-" seq "\"}"
#define CHILD_ID "node-1234abcd"
#define GM_HEARTBEAT_ID (ER_ID_HEARTBEAT_BASE + ER_GM_NODE_ID)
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

typedef struct {
	bool present;
	uint8_t uid[HQ_RFID_UID_MAX_LEN];
	size_t len;
} fake_reader_t;

static hq_can_t s_node_can;
static hq_can_t s_gateway_can;
static hq_can_consumer_t s_heartbeat_consumer;
static er_device_t s_node;
static canopen_context_t s_canopen;
static er_gateway_t s_gateway;
static hq_entity_t s_gateway_entity;
static hq_entity_value_t
	s_node_storage[HQ_CONTRACT_ER_RFID_NODE_STORAGE_COUNT];
static hq_entity_value_t
	s_gateway_storage[HQ_CONTRACT_ER_GATEWAY_STORAGE_COUNT];
static atomic_uint s_now_ms;
static fake_reader_t s_reader;
/* What a wait is looking for. */
static const char *s_expected;

static bool reader_poll(void *context, uint8_t *uid, size_t *len)
{
	const fake_reader_t *reader = context;

	if (!reader->present) {
		return false;
	}
	memcpy(uid, reader->uid, reader->len);
	*len = reader->len;
	return true;
}

static const hq_rfid_driver_t s_reader_driver = { .poll = reader_poll };

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "rfid", .rfid_driver = &s_reader_driver,
	  .rfid_context = &s_reader },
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
	s_canopen.adapter.node_id = NODE_ID;
	s_canopen.adapter.vendor_id = HQ_CONTRACT_ER_RFID_NODE_CANOPEN_VENDOR_ID;
	s_canopen.adapter.product_code =
		HQ_CONTRACT_ER_RFID_NODE_CANOPEN_PRODUCT_CODE;
	s_canopen.adapter.contract_rev = HQ_CONTRACT_ER_RFID_NODE_REV_U32;
	s_canopen.adapter.serial_number = SERIAL_NUMBER;
	s_canopen.adapter.boot_id = BOOT_ID;
	memset(&device_config, 0, sizeof(device_config));
	device_config.contract = &hq_contract_er_rfid_node_entity_table;
	device_config.storage = s_node_storage;
	device_config.storage_capacity = ARRAY_SIZE(s_node_storage);
	device_config.channels = s_channels;
	device_config.channel_count = ARRAY_SIZE(s_channels);
	device_config.heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS;
	device_config.now_ms = fake_now_ms;
	device_config.integration = &s_integration;
	TEST_ASSERT_TRUE(er_device_init(&s_node, &device_config));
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

	integration_stub_reset();
	memset(&s_node_can, 0, sizeof(s_node_can));
	memset(&s_gateway_can, 0, sizeof(s_gateway_can));
	memset(&s_node, 0, sizeof(s_node));
	memset(&s_canopen, 0, sizeof(s_canopen));
	memset(&s_gateway, 0, sizeof(s_gateway));
	memset(&s_gateway_entity, 0, sizeof(s_gateway_entity));
	memset(s_node_storage, 0, sizeof(s_node_storage));
	memset(s_gateway_storage, 0, sizeof(s_gateway_storage));
	memset(&s_reader, 0, sizeof(s_reader));
	atomic_init(&s_now_ms, 0u);
	atomic_init(&s_canopen.heartbeat_pending, false);
	s_heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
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
		(void)er_device_step(&s_node);
		er_gateway_step(&s_gateway);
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

static bool child_ready(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE_ID);

	/* The FIFO is read to its end. */
	return node != NULL && atomic_load(&node->child_ready) &&
	       !node->child_fifo.pending;
}

static bool state_is_expected(void)
{
	size_t count = hq_integration_stub.child_state_count;

	return count > 0u &&
	       strcmp(hq_integration_stub.child_states[count - 1u],
		      s_expected) == 0;
}

static bool event_is_expected(void)
{
	size_t count = hq_integration_stub.child_event_count;

	return count > 0u &&
	       strcmp(hq_integration_stub.child_event_data[count - 1u],
		      s_expected) == 0;
}

static void discover_node(void)
{
	TEST_ASSERT_TRUE(wait_for(child_ready, WAIT_TIMEOUT_MS));
}

static void present_card(const uint8_t *uid, size_t len)
{
	memcpy(s_reader.uid, uid, len);
	s_reader.len = len;
	s_reader.present = true;
}

static void expect_state(const char *document)
{
	s_expected = document;
	TEST_ASSERT_TRUE_MESSAGE(wait_for(state_is_expected, WAIT_TIMEOUT_MS),
				 document);
}

static void expect_tag(const char *data)
{
	s_expected = data;
	TEST_ASSERT_TRUE_MESSAGE(wait_for(event_is_expected, WAIT_TIMEOUT_MS),
				 data);
	TEST_ASSERT_EQUAL_STRING(
		"tag_detected",
		hq_integration_stub
			.child_event_names[hq_integration_stub.child_event_count - 1u]);
}

static const uint8_t s_short_uid[] = { 0x04u, 0xa1u, 0xb2u, 0xc3u };
static const uint8_t s_long_uid[] = { 0x04u, 0x00u, 0x2bu, 0x3cu,
				      0x4du, 0x5eu, 0xffu };

static void test_four_byte_uid_reaches_state_and_event(void)
{
	discover_node();
	present_card(s_short_uid, sizeof(s_short_uid));
	expect_tag("{\"uid\":\"04a1b2c3\"" EVENT_ID("1"));
	expect_state("{\"rfid\":{\"present\":true,\"uid\":\"04a1b2c3\"}}");
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_event_count);
}

static void test_seven_byte_uid_reaches_state_and_event(void)
{
	discover_node();
	present_card(s_long_uid, sizeof(s_long_uid));
	expect_tag("{\"uid\":\"04002b3c4d5eff\"" EVENT_ID("1"));
	expect_state("{\"rfid\":{\"present\":true,\"uid\":\"04002b3c4d5eff\"}}");
}

/* The reader block ends the old presentation and starts the new one in one
 * step: both events must reach the gateway, in that order. */
static void test_card_swap_publishes_both_events_in_order(void)
{
	discover_node();
	present_card(s_short_uid, sizeof(s_short_uid));
	expect_tag("{\"uid\":\"04a1b2c3\"" EVENT_ID("1"));
	present_card(s_long_uid, sizeof(s_long_uid));
	expect_tag("{\"uid\":\"04002b3c4d5eff\"" EVENT_ID("3"));
	expect_state("{\"rfid\":{\"present\":true,\"uid\":\"04002b3c4d5eff\"}}");
	TEST_ASSERT_EQUAL_UINT(3u, hq_integration_stub.child_event_count);
	TEST_ASSERT_EQUAL_STRING("tag_removed",
				 hq_integration_stub.child_event_names[1]);
	TEST_ASSERT_EQUAL_STRING("{\"event_id\":\"" CHILD_ID "-0000b007-2\"}",
				 hq_integration_stub.child_event_data[1]);
}

static void test_ten_byte_uid_is_rejected_and_counted(void)
{
	static const uint8_t uid[] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u };

	discover_node();
	present_card(uid, sizeof(uid));
	expect_state("{\"rfid\":{\"present\":true,\"uid\":\"\"}}");
	pump(200u);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);
	TEST_ASSERT_EQUAL_UINT32(1u, hq_entity_canopen_rejected_uids(&s_node.dev));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_four_byte_uid_reaches_state_and_event);
	RUN_TEST(test_seven_byte_uid_reaches_state_and_event);
	RUN_TEST(test_card_swap_publishes_both_events_in_order);
	RUN_TEST(test_ten_byte_uid_is_rejected_and_counted);
	return UNITY_END();
}
