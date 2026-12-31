#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"
#include "hq_contract_er_multi_io_canopen.h"

#include "er_device.h"
#include "hal_posix_can.h"
#include "hal_posix_inspect.h"
#include "hq_entity_canopen.h"
#include "301/CO_ODinterface.h"
#include "OD.h"
#include "osal_task.h"
#include "unity.h"

#define BUS "loop:er_canopen_node_test"
#define NODE_ID HQ_CONTRACT_ER_MULTI_IO_CANOPEN_DEFAULT_NODE_ID
#define SDO_REQUEST_ID (0x600u + NODE_ID)
#define SDO_RESPONSE_ID (0x580u + NODE_ID)
#define GM_HEARTBEAT_ID (0x700u + 100u)
#define OUTPUT_PIN 2u
#define INPUT_PIN 10u
#define HEARTBEAT_TIMEOUT_MS 40u
#define LOG_CAPACITY 128u
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#define OUT1_SET_INDEX HQ_CONTRACT_ER_MULTI_IO_CANOPEN_COMMAND_OUT1_SET_INDEX
#define OUT1_SET_TRIGGER \
	HQ_CONTRACT_ER_MULTI_IO_CANOPEN_COMMAND_OUT1_SET_TRIGGER_SUBINDEX
#define OUT1_SET_ON HQ_CONTRACT_ER_MULTI_IO_CANOPEN_COMMAND_OUT1_SET_ON_SUBINDEX
#define OUT1_SET_LEVEL \
	HQ_CONTRACT_ER_MULTI_IO_CANOPEN_COMMAND_OUT1_SET_LEVEL_SUBINDEX
#define GAME_ACTIVE_INDEX HQ_CONTRACT_ER_MULTI_IO_CANOPEN_GAME_ACTIVE_INDEX
#define GAME_ACTIVE_SUBINDEX \
	HQ_CONTRACT_ER_MULTI_IO_CANOPEN_GAME_ACTIVE_SUBINDEX
#define IN1_TPDO_ID \
	(HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_IN1_TPDO_COB_ID_BASE + NODE_ID)
#define IN1_TPDO_SIZE HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_IN1_TPDO_SIZE
#define IN1_ACTIVE_OFFSET \
	HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_IN1_TPDO_ACTIVE_OFFSET

typedef struct {
	hq_entity_canopen_config_t adapter;
	atomic_bool heartbeat_pending;
} canopen_context_t;

typedef struct {
	pthread_mutex_t lock;
	hal_can_frame_t frames[LOG_CAPACITY];
	size_t count;
} rx_log_t;

static hq_can_t s_node_can;
static hq_can_t s_client_can;
static hq_can_consumer_t s_client_consumer;
static hq_can_consumer_t s_heartbeat_consumer;
static rx_log_t s_log;
static er_device_t s_device;
static canopen_context_t s_canopen;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT];
static uint32_t s_now_ms;
static bool s_skip_nmt_start;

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

static void rx_collect(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	rx_log_t *log = user;

	(void)can;
	pthread_mutex_lock(&log->lock);
	if (log->count < LOG_CAPACITY) {
		log->frames[log->count++] = *frame;
	}
	pthread_mutex_unlock(&log->lock);
}

static void rx_clear(void)
{
	pthread_mutex_lock(&s_log.lock);
	s_log.count = 0u;
	pthread_mutex_unlock(&s_log.lock);
}

static bool rx_find_since(size_t first, uint32_t id, hal_can_frame_t *result)
{
	bool found = false;
	size_t index;

	pthread_mutex_lock(&s_log.lock);
	for (index = first; index < s_log.count; index++) {
		if (s_log.frames[index].id == id) {
			*result = s_log.frames[index];
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&s_log.lock);
	return found;
}

static bool rx_find_last(uint32_t id, hal_can_frame_t *result)
{
	bool found = false;
	size_t index;

	pthread_mutex_lock(&s_log.lock);
	for (index = s_log.count; index > 0u; index--) {
		if (s_log.frames[index - 1u].id == id) {
			*result = s_log.frames[index - 1u];
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&s_log.lock);
	return found;
}

static uint32_t fake_now_ms(void *context)
{
	(void)context;
	return s_now_ms;
}

static void pump(unsigned int milliseconds)
{
	unsigned int elapsed;

	for (elapsed = 0u; elapsed < milliseconds; elapsed += 2u) {
		s_now_ms += 2u;
		(void)er_device_step(&s_device);
		(void)osal_task_delay_ms(2u);
	}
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
	    frame->len >= 1u) {
		atomic_store(&canopen->heartbeat_pending, true);
	}
}

static void start_nmt(void)
{
	hal_can_frame_t frame;

	memset(&frame, 0, sizeof(frame));
	frame.id = 0u;
	frame.len = 2u;
	frame.data[0] = 0x01u;
	frame.data[1] = NODE_ID;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_client_can, &frame, 20u));
	pump(20u);
	rx_clear();
}

void setUp(void)
{
	er_device_config_t device_config;
	hal_can_filter_t filter = { .id = 0u, .mask = 0u, .extended = false };
	hal_can_filter_t heartbeat_filter = {
		.id = GM_HEARTBEAT_ID,
		.mask = 0x7ffu,
		.extended = false,
	};

	memset(&s_node_can, 0, sizeof(s_node_can));
	memset(&s_client_can, 0, sizeof(s_client_can));
	memset(&s_device, 0, sizeof(s_device));
	memset(&s_canopen, 0, sizeof(s_canopen));
	memset(s_storage, 0, sizeof(s_storage));
	memset(&s_log, 0, sizeof(s_log));
	pthread_mutex_init(&s_log.lock, NULL);
	s_client_consumer = HQ_CAN_CONSUMER_INVALID;
	s_heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
	s_now_ms = 0u;
	atomic_init(&s_canopen.heartbeat_pending, false);
	start_can(&s_node_can, 0u);
	start_can(&s_client_can, 1u);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_client_can, &filter, rx_collect,
					       &s_log, &s_client_consumer));
	TEST_ASSERT_EQUAL_INT(
		HQ_CAN_OK,
		hq_can_subscribe(&s_node_can, &heartbeat_filter, on_heartbeat_frame,
				 &s_canopen, &s_heartbeat_consumer));

	s_canopen.adapter.can = &s_node_can;
	s_canopen.adapter.node_id = NODE_ID;
	s_canopen.adapter.vendor_id = HQ_CONTRACT_ER_MULTI_IO_CANOPEN_VENDOR_ID;
	s_canopen.adapter.product_code =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PRODUCT_CODE;
	s_canopen.adapter.contract_rev = HQ_CONTRACT_ER_MULTI_IO_REV_U32;
	s_canopen.adapter.serial_number = 0x12345678u;
	memset(&device_config, 0, sizeof(device_config));
	device_config.contract = &hq_contract_er_multi_io_entity_table;
	device_config.storage = s_storage;
	device_config.storage_capacity = ARRAY_SIZE(s_storage);
	device_config.channels = s_channels;
	device_config.channel_count = ARRAY_SIZE(s_channels);
	device_config.heartbeat_timeout_ms = HEARTBEAT_TIMEOUT_MS;
	device_config.now_ms = fake_now_ms;
	device_config.integration = &s_integration;
	TEST_ASSERT_TRUE(er_device_init(&s_device, &device_config));
	if (!s_skip_nmt_start) {
		start_nmt();
	}
}

void tearDown(void)
{
	er_device_deinit(&s_device);
	if (s_heartbeat_consumer != HQ_CAN_CONSUMER_INVALID) {
		(void)hq_can_unsubscribe(&s_node_can, s_heartbeat_consumer);
	}
	if (s_client_consumer != HQ_CAN_CONSUMER_INVALID) {
		(void)hq_can_unsubscribe(&s_client_can, s_client_consumer);
	}
	(void)hq_can_deinit(&s_client_can);
	(void)hq_can_deinit(&s_node_can);
	pthread_mutex_destroy(&s_log.lock);
}

static uint32_t get_u32(const uint8_t *source)
{
	return (uint32_t)source[0] | ((uint32_t)source[1] << 8u) |
	       ((uint32_t)source[2] << 16u) | ((uint32_t)source[3] << 24u);
}

static bool sdo_transaction(const hal_can_frame_t *request,
			    hal_can_frame_t *response)
{
	size_t first;
	unsigned int attempt;

	pthread_mutex_lock(&s_log.lock);
	first = s_log.count;
	pthread_mutex_unlock(&s_log.lock);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_client_can, request, 20u));
	for (attempt = 0u; attempt < 100u; attempt++) {
		if (rx_find_since(first, SDO_RESPONSE_ID, response)) {
			return true;
		}
		pump(2u);
	}
	return rx_find_since(first, SDO_RESPONSE_ID, response);
}

static uint32_t sdo_write_expedited(uint16_t index, uint8_t subindex,
				    const void *data, uint8_t size)
{
	hal_can_frame_t request;
	hal_can_frame_t response;

	TEST_ASSERT_TRUE(size >= 1u && size <= 4u);
	memset(&request, 0, sizeof(request));
	request.id = SDO_REQUEST_ID;
	request.len = 8u;
	request.data[0] = (uint8_t)(0x23u | ((4u - size) << 2u));
	request.data[1] = (uint8_t)index;
	request.data[2] = (uint8_t)(index >> 8u);
	request.data[3] = subindex;
	memcpy(&request.data[4], data, size);
	TEST_ASSERT_TRUE(sdo_transaction(&request, &response));
	if (response.data[0] == 0x80u) {
		return get_u32(&response.data[4]);
	}
	TEST_ASSERT_EQUAL_UINT8(0x60u, response.data[0]);
	return 0u;
}

static void set_output(bool on, uint32_t level)
{
	uint8_t value = on ? 1u : 0u;
	uint8_t trigger = 1u;

	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT1_SET_INDEX, OUT1_SET_ON, &value,
					sizeof(value)));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT1_SET_INDEX, OUT1_SET_LEVEL, &level,
					sizeof(level)));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT1_SET_INDEX, OUT1_SET_TRIGGER, &trigger,
					sizeof(trigger)));
	pump(4u);
}

static int output_raw_level(void)
{
	int raw_level = -1;

	TEST_ASSERT_EQUAL_INT(
		HAL_OK, hal_posix_gpio_get_raw_state(OUTPUT_PIN, &raw_level));
	return raw_level;
}

static void test_sdo_command_drives_output_pin(void)
{
	hq_entity_value_t value;

	set_output(true, 80u);
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&s_device.dev, "out1", "on", &value));
	TEST_ASSERT_TRUE(value.as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&s_device.dev, "out1", "level",
						  &value));
	TEST_ASSERT_EQUAL_UINT32(80u, value.as.uint_value);

	set_output(false, 80u);
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_input_edge_is_carried_by_generated_tpdo(void)
{
	hal_can_frame_t frame;
	hq_entity_value_t value;

	rx_clear();
	TEST_ASSERT_EQUAL_INT(
		HAL_OK, hal_posix_gpio_set_input_raw_level(INPUT_PIN, 1));
	pump(70u);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&s_device.dev, "in1", "active",
						  &value));
	TEST_ASSERT_TRUE(value.as.boolean);
	TEST_ASSERT_TRUE(rx_find_last(IN1_TPDO_ID, &frame));
	TEST_ASSERT_EQUAL_UINT8(IN1_TPDO_SIZE, frame.len);
	TEST_ASSERT_EQUAL_UINT8(1u, frame.data[IN1_ACTIVE_OFFSET]);
}

static size_t rx_count(uint32_t id, const hal_can_frame_t *expected)
{
	size_t matches = 0u;
	size_t index;

	pthread_mutex_lock(&s_log.lock);
	for (index = 0u; index < s_log.count; index++) {
		const hal_can_frame_t *frame = &s_log.frames[index];

		if (frame->id == id && frame->len == expected->len &&
		    memcmp(frame->data, expected->data, expected->len) == 0) {
			matches++;
		}
	}
	pthread_mutex_unlock(&s_log.lock);
	return matches;
}

static void test_unchanged_node_repeats_its_tpdo_on_the_event_timer(void)
{
	hal_can_frame_t unchanged = { .len = IN1_TPDO_SIZE };

	pump(20u);
	rx_clear();
	/* Two periods of the default 1000 ms event timer, nothing changes. */
	pump(2200u);
	TEST_ASSERT_GREATER_OR_EQUAL_size_t(2u,
					    rx_count(IN1_TPDO_ID, &unchanged));
}

static void write_game_active(bool active)
{
	uint8_t value = active ? 1u : 0u;

	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(GAME_ACTIVE_INDEX, GAME_ACTIVE_SUBINDEX,
					&value, sizeof(value)));
}

static void send_game_master_heartbeat(void)
{
	hal_can_frame_t heartbeat;

	memset(&heartbeat, 0, sizeof(heartbeat));
	heartbeat.id = GM_HEARTBEAT_ID;
	heartbeat.len = 1u;
	heartbeat.data[0] = 0x05u;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_send(&s_client_can, &heartbeat, 20u));
	pump(4u);
}

static void lose_heartbeat(void)
{
	s_now_ms += HEARTBEAT_TIMEOUT_MS + 1u;
	TEST_ASSERT_EQUAL_INT(0, er_device_step(&s_device));
}

static void start_game_and_drive_output(void)
{
	write_game_active(true);
	send_game_master_heartbeat();
	set_output(true, 100u);
	send_game_master_heartbeat();
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(1, output_raw_level());
}

static void test_game_master_heartbeat_loss_enters_failsafe(void)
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

	/* No write to the game object is needed. */
	send_game_master_heartbeat();
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_heartbeat_while_not_active_changes_nothing(void)
{
	start_game_and_drive_output();
	lose_heartbeat();
	write_game_active(false);

	send_game_master_heartbeat();
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_reset_clears_the_latch_and_supervision_restarts(void)
{
	hq_entity_command_result_t result = { 0 };

	start_game_and_drive_output();
	lose_heartbeat();

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_device.dev, "reset", NULL, 0u,
						 &result));
	pump(4u);
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	lose_heartbeat();
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_device.dev));
}

static void test_reset_over_sdo_clears_the_latch(void)
{
	uint8_t trigger = 1u;

	start_game_and_drive_output();
	lose_heartbeat();

	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(
			    HQ_CONTRACT_ER_MULTI_IO_CANOPEN_RESET_INDEX,
			    HQ_CONTRACT_ER_MULTI_IO_CANOPEN_RESET_SUBINDEX,
			    &trigger, sizeof(trigger)));
	pump(4u);
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_device.dev));
	TEST_ASSERT_EQUAL_INT(0, output_raw_level());
}

static void test_heartbeat_never_makes_the_game_active(void)
{
	send_game_master_heartbeat();
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_device.dev));
	lose_heartbeat();
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_device.dev));
}

/* Number of logged frames with @p id whose first data byte is @p byte0
 * (byte0 < 0: any). */
static size_t rx_count_state(uint32_t id, int byte0)
{
	size_t matches = 0u;
	size_t index;

	pthread_mutex_lock(&s_log.lock);
	for (index = 0u; index < s_log.count; index++) {
		const hal_can_frame_t *frame = &s_log.frames[index];

		if (frame->id == id &&
		    (byte0 < 0 || (frame->len > 0u && frame->data[0] == byte0))) {
			matches++;
		}
	}
	pthread_mutex_unlock(&s_log.lock);
	return matches;
}

static void test_node_boots_preoperational_and_waits_for_nmt_start(void)
{
	const uint32_t heartbeat_id = 0x700u + NODE_ID;

	tearDown();
	s_skip_nmt_start = true;
	setUp();
	s_skip_nmt_start = false;

	TEST_ASSERT_EQUAL_INT(
		HAL_OK, hal_posix_gpio_set_input_raw_level(INPUT_PIN, 1));
	pump(1200u);
	/* Boot-up, then pre-operational heartbeats; no TPDO despite a change. */
	TEST_ASSERT_EQUAL_size_t(1u, rx_count_state(heartbeat_id, 0x00));
	TEST_ASSERT_GREATER_OR_EQUAL_size_t(1u,
					    rx_count_state(heartbeat_id, 0x7F));
	TEST_ASSERT_EQUAL_size_t(0u, rx_count_state(heartbeat_id, 0x05));
	TEST_ASSERT_EQUAL_size_t(0u, rx_count_state(IN1_TPDO_ID, -1));

	start_nmt();
	pump(1200u);
	TEST_ASSERT_GREATER_OR_EQUAL_size_t(1u,
					    rx_count_state(heartbeat_id, 0x05));
	TEST_ASSERT_GREATER_OR_EQUAL_size_t(1u,
					    rx_count_state(IN1_TPDO_ID, -1));
}

static uint32_t sdo_read_expedited(uint16_t index, uint8_t subindex,
				   uint8_t size)
{
	hal_can_frame_t request;
	hal_can_frame_t response;
	uint32_t value;

	memset(&request, 0, sizeof(request));
	request.id = SDO_REQUEST_ID;
	request.len = 8u;
	request.data[0] = 0x40u;
	request.data[1] = (uint8_t)index;
	request.data[2] = (uint8_t)(index >> 8u);
	request.data[3] = subindex;
	TEST_ASSERT_TRUE(sdo_transaction(&request, &response));
	TEST_ASSERT_EQUAL_HEX8(0x43u | ((4u - size) << 2u), response.data[0]);
	value = get_u32(&response.data[4]);
	return size == 4u ? value : value & ((1u << (size * 8u)) - 1u);
}

static void test_sdo_reads_and_writes_a_node_parameter(void)
{
	const uint16_t failsafe_index =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PARAMETER_OUT1_FAILSAFE_INDEX;
	const uint8_t failsafe_sub =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PARAMETER_OUT1_FAILSAFE_SUBINDEX;
	uint8_t hold = 2u;
	uint16_t period_ms = 100u;
	hq_entity_value_t value;

	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_read_expedited(failsafe_index, failsafe_sub, 1u));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(failsafe_index, failsafe_sub, &hold,
					sizeof(hold)));
	pump(4u);
	TEST_ASSERT_EQUAL_UINT32(
		2u, sdo_read_expedited(failsafe_index, failsafe_sub, 1u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_device.dev, "out1",
						  "failsafe", &value));
	TEST_ASSERT_EQUAL_STRING("hold", value.as.string);

	/* Producer heartbeat time, a communication object of the node. */
	TEST_ASSERT_EQUAL_UINT32(500u, sdo_read_expedited(0x1017u, 0u, 2u));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(0x1017u, 0u, &period_ms,
					sizeof(period_ms)));
	TEST_ASSERT_EQUAL_UINT32(100u, sdo_read_expedited(0x1017u, 0u, 2u));
}

static unsigned int s_param_saves;
static hq_entity_status_t s_param_save_status;

static hq_entity_status_t mock_param_save(void *context, const char *key,
					  const hq_entity_value_t *value)
{
	(void)context;
	(void)key;
	(void)value;
	s_param_saves++;
	return s_param_save_status;
}

/* The write callback of the OD alone, without a step of the node. */
static void od_write_parameter(uint16_t index, uint8_t subindex, uint8_t value)
{
	OD_IO_t io;
	OD_size_t count = 0u;

	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_getSub(OD_find(OD, index), subindex,
						&io, false));
	TEST_ASSERT_EQUAL_INT(ODR_OK, io.write(&io.stream, &value,
					       sizeof(value), &count));
}

static void test_parameter_is_saved_by_the_step_not_the_sdo_callback(void)
{
	const uint16_t index =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PARAMETER_OUT1_FAILSAFE_INDEX;
	const uint8_t subindex =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PARAMETER_OUT1_FAILSAFE_SUBINDEX;
	const hq_entity_param_store_t store = { .save = mock_param_save };
	hq_entity_value_t value;

	s_param_saves = 0u;
	s_param_save_status = HQ_ENTITY_OK;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_load(&s_device.dev, &store));
	od_write_parameter(index, subindex, 2u);
	TEST_ASSERT_EQUAL_UINT(0u, s_param_saves);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_device.dev, "out1",
						  "failsafe", &value));
	TEST_ASSERT_EQUAL_STRING("hold", value.as.string);
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(1u, s_param_saves);
	TEST_ASSERT_EQUAL_UINT32(
		0u, hq_entity_canopen_param_save_failures(&s_device.dev));

	/* A failure is counted; writing the same value saves again. */
	s_param_save_status = HQ_ENTITY_ERR_STORE;
	od_write_parameter(index, subindex, 1u);
	pump(4u);
	TEST_ASSERT_EQUAL_UINT32(
		1u, hq_entity_canopen_param_save_failures(&s_device.dev));
	s_param_save_status = HQ_ENTITY_OK;
	od_write_parameter(index, subindex, 1u);
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(3u, s_param_saves);

	/* Stopped before the next step: saved on the way out. */
	od_write_parameter(index, subindex, 0u);
	hq_entity_canopen_stop(&s_device.dev);
	TEST_ASSERT_EQUAL_UINT(4u, s_param_saves);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_sdo_command_drives_output_pin);
	RUN_TEST(test_input_edge_is_carried_by_generated_tpdo);
	RUN_TEST(test_unchanged_node_repeats_its_tpdo_on_the_event_timer);
	RUN_TEST(test_game_master_heartbeat_loss_enters_failsafe);
	RUN_TEST(test_returning_heartbeat_clears_the_latch_and_moves_no_output);
	RUN_TEST(test_heartbeat_while_not_active_changes_nothing);
	RUN_TEST(test_reset_clears_the_latch_and_supervision_restarts);
	RUN_TEST(test_reset_over_sdo_clears_the_latch);
	RUN_TEST(test_heartbeat_never_makes_the_game_active);
	RUN_TEST(test_node_boots_preoperational_and_waits_for_nmt_start);
	RUN_TEST(test_sdo_reads_and_writes_a_node_parameter);
	RUN_TEST(test_parameter_is_saved_by_the_step_not_the_sdo_callback);
	return UNITY_END();
}
