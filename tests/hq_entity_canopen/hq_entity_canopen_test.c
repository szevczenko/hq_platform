#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "301/CO_ODinterface.h"
#include "OD.h"
#include "hal_posix_can.h"
#include "hq_entity_canopen.h"
#include "osal_task.h"
#include "unity.h"

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_hq_entity_canopen_test.h"
#include "hq_contract_hq_entity_canopen_test_canopen.h"

#define NODE_ID 1u
#define SDO_REQUEST_ID (0x600u + NODE_ID)
#define SDO_RESPONSE_ID (0x580u + NODE_ID)
#define GAME_ACTIVE_INDEX 0x2001u
#define IDENTITY_INDEX 0x1018u
#define READER_STATE_INDEX 0x2100u
#define OUT_STATE_INDEX 0x2101u
#define READER_EVENT_INDEX 0x2400u
#define WRITE_COMMAND_INDEX \
	HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_COMMAND_WRITE_INDEX
#define OUT_SET_COMMAND_INDEX \
	HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_COMMAND_OUT_SET_INDEX
#define OUT_PULSE_COMMAND_INDEX \
	HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_COMMAND_OUT_PULSE_INDEX
#define RESET_INDEX 0x2003u
#define THRESHOLD_PARAMETER_INDEX \
	HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_PARAMETER_THRESHOLD_INDEX
#define LABEL_PARAMETER_INDEX \
	HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_PARAMETER_LABEL_INDEX
#define READER_TPDO_ID \
	(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_ENTITY_READER_TPDO_COB_ID_BASE + NODE_ID)
#define READER_UID_TPDO_ID \
	(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_ENTITY_READER_UID_TPDO_COB_ID_BASE + NODE_ID)
#define OUT_TPDO_ID \
	(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_ENTITY_OUT_TPDO_COB_ID_BASE + NODE_ID)
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#define LOG_CAPACITY 128u
#define MAX_HANDLER_PARAMS 4u
#define HANDLER_STRING_CAPACITY 257u

typedef struct {
	pthread_mutex_t lock;
	hal_can_frame_t frames[LOG_CAPACITY];
	size_t count;
} rx_log_t;

static hq_can_t s_node_can;
static hq_can_t s_client_can;
static hq_can_consumer_t s_client_consumer;
static rx_log_t s_log;
static hq_entity_t s_dev;
static hq_entity_value_t s_storage[HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_STORAGE_COUNT];
static uint32_t s_now;
static unsigned int s_handler_calls;
static char s_last_command[64];
static hq_entity_value_t s_last_params[MAX_HANDLER_PARAMS];
static size_t s_last_param_count;
static char s_last_strings[MAX_HANDLER_PARAMS][HANDLER_STRING_CAPACITY];
static unsigned int s_save_calls;
static unsigned int s_param_change_calls;
static char s_saved_label[HANDLER_STRING_CAPACITY];
static char s_changed_label[HANDLER_STRING_CAPACITY];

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

static size_t rx_count(void)
{
	size_t count;

	pthread_mutex_lock(&s_log.lock);
	count = s_log.count;
	pthread_mutex_unlock(&s_log.lock);
	return count;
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
		if (id == 0u || s_log.frames[index].id == id) {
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

static void pump(unsigned int milliseconds)
{
	unsigned int elapsed;

	for (elapsed = 0u; elapsed < milliseconds; elapsed += 2u) {
		s_now += 2u;
		(void)hq_entity_canopen_step(&s_dev, s_now);
		(void)osal_task_delay_ms(2u);
	}
}

static void start_can(hq_can_t *can, hal_can_controller_t controller)
{
	hq_can_config_t config;

	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_posix_can_bind(controller, "loop:hq_entity_canopen_test"));
	hq_can_config_default(&config, controller);
	config.rx_poll_ms = 1u;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(can, &config));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(can));
}

static hq_entity_status_t record_command(
	hq_entity_t *dev, const hq_entity_desc_t *entity,
	const hq_entity_command_desc_t *command,
	const hq_entity_value_t *params, size_t count,
	hq_entity_command_result_t *result, void *user)
{
	size_t index;

	(void)entity;
	(void)result;
	(void)user;
	s_handler_calls++;
	(void)snprintf(s_last_command, sizeof(s_last_command), "%s",
		       command->wire_name);
	s_last_param_count = count;
	memset(s_last_params, 0, sizeof(s_last_params));
	memset(s_last_strings, 0, sizeof(s_last_strings));
	for (index = 0; index < count && index < MAX_HANDLER_PARAMS; index++) {
		s_last_params[index] = params[index];
		if (params[index].type == HQ_ENTITY_VALUE_STRING ||
		    params[index].type == HQ_ENTITY_VALUE_ENUM) {
			(void)snprintf(s_last_strings[index], HANDLER_STRING_CAPACITY,
				       "%s", params[index].as.string);
			s_last_params[index].as.string = s_last_strings[index];
		}
		if (strcmp(command->wire_name, "out.set") == 0) {
			if (strcmp(params[index].id, "on") == 0) {
				(void)hq_entity_set_bool(dev, "out", "on",
							 params[index].as.boolean);
			} else if (strcmp(params[index].id, "level") == 0) {
				(void)hq_entity_set_uint(dev, "out", "level",
							 params[index].as.uint_value);
			}
		}
	}
	return HQ_ENTITY_OK;
}

static hq_entity_status_t save_parameter(void *context, const char *key,
					 const hq_entity_value_t *value)
{
	(void)context;
	s_save_calls++;
	if (strcmp(key, "label") == 0 && value->type == HQ_ENTITY_VALUE_STRING) {
		(void)snprintf(s_saved_label, sizeof(s_saved_label), "%s",
			       value->as.string);
	}
	return HQ_ENTITY_OK;
}

static void parameter_changed(hq_entity_t *dev, const hq_entity_desc_t *entity,
			      const hq_entity_field_desc_t *param,
			      const hq_entity_value_t *value, void *user)
{
	(void)dev;
	(void)entity;
	(void)user;
	s_param_change_calls++;
	if (strcmp(param->id, "label") == 0 && value->type == HQ_ENTITY_VALUE_STRING) {
		(void)snprintf(s_changed_label, sizeof(s_changed_label), "%s",
			       value->as.string);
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

static void send_nmt(uint8_t command)
{
	hal_can_frame_t frame;

	memset(&frame, 0, sizeof(frame));
	frame.id = 0u;
	frame.len = 2u;
	frame.data[0] = command;
	frame.data[1] = NODE_ID;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_client_can, &frame, 20u));
	pump(20u);
	rx_clear();
}

static hq_entity_canopen_result_t start_adapter(uint8_t node_id)
{
	hq_entity_canopen_config_t config;

	memset(&config, 0, sizeof(config));
	config.can = &s_node_can;
	config.node_id = node_id;
	config.vendor_id = HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_VENDOR_ID;
	config.product_code = HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_PRODUCT_CODE;
	config.contract_rev = HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_REV_U32;
	config.serial_number = 0x89ABCDEFul;
	config.command_queue_size = 4u;
	return hq_entity_canopen_start(&s_dev, &config);
}

void setUp(void)
{
	hq_entity_param_store_t store = { 0 };
	hal_can_filter_t filter = { .id = 0u, .mask = 0u, .extended = false };

	memset(&s_node_can, 0, sizeof(s_node_can));
	memset(&s_client_can, 0, sizeof(s_client_can));
	memset(&s_dev, 0, sizeof(s_dev));
	memset(s_storage, 0, sizeof(s_storage));
	memset(&s_log, 0, sizeof(s_log));
	pthread_mutex_init(&s_log.lock, NULL);
	s_client_consumer = HQ_CAN_CONSUMER_INVALID;
	s_now = 0u;
	s_handler_calls = 0u;
	s_last_param_count = 0u;
	s_save_calls = 0u;
	s_param_change_calls = 0u;
	memset(s_last_command, 0, sizeof(s_last_command));
	memset(s_last_params, 0, sizeof(s_last_params));
	memset(s_last_strings, 0, sizeof(s_last_strings));
	memset(s_saved_label, 0, sizeof(s_saved_label));
	memset(s_changed_label, 0, sizeof(s_changed_label));
	start_can(&s_node_can, 0u);
	start_can(&s_client_can, 1u);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_client_can, &filter, rx_collect,
					       &s_log, &s_client_consumer));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&s_dev,
					     &hq_contract_hq_entity_canopen_test_entity_table,
					     s_storage, ARRAY_SIZE(s_storage)));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&s_dev, NULL, record_command, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&s_dev, "out", record_command, NULL));
	store.save = save_parameter;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_param_load(&s_dev, &store));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_param_changed(&s_dev, NULL,
							 parameter_changed, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK, start_adapter(NODE_ID));
	start_nmt();
}

void tearDown(void)
{
	hq_entity_canopen_stop(&s_dev);
	if (s_client_consumer != HQ_CAN_CONSUMER_INVALID) {
		(void)hq_can_unsubscribe(&s_client_can, s_client_consumer);
	}
	(void)hq_can_deinit(&s_client_can);
	(void)hq_can_deinit(&s_node_can);
	pthread_mutex_destroy(&s_log.lock);
}

static ODR_t od_write(uint16_t index, uint8_t subindex, const void *data,
		      OD_size_t size)
{
	OD_entry_t *entry = OD_find(OD, index);
	OD_IO_t io;
	OD_size_t written = 0u;
	ODR_t result = OD_getSub(entry, subindex, &io, false);

	if (result != ODR_OK) {
		return result;
	}
	return io.write(&io.stream, data, size, &written);
}

static void put_u32(uint8_t *destination, uint32_t value)
{
	destination[0] = (uint8_t)value;
	destination[1] = (uint8_t)(value >> 8u);
	destination[2] = (uint8_t)(value >> 16u);
	destination[3] = (uint8_t)(value >> 24u);
}

static uint32_t get_u32(const uint8_t *source)
{
	return (uint32_t)source[0] | ((uint32_t)source[1] << 8u) |
	       ((uint32_t)source[2] << 16u) | ((uint32_t)source[3] << 24u);
}

static bool sdo_transaction(const hal_can_frame_t *request,
			    hal_can_frame_t *response)
{
	size_t first = rx_count();
	unsigned int attempt;

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_send(&s_client_can, request, 20u));
	for (attempt = 0u; attempt < 100u; attempt++) {
		if (rx_find_since(first, SDO_RESPONSE_ID, response)) {
			return true;
		}
		pump(2u);
	}
	return rx_find_since(first, SDO_RESPONSE_ID, response);
}

static uint32_t expedited_abort_code(const hal_can_frame_t *response)
{
	if (response->data[0] == 0x80u) {
		return get_u32(&response->data[4]);
	}
	TEST_ASSERT_EQUAL_UINT8(0x60u, response->data[0]);
	return 0u;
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
	return expedited_abort_code(&response);
}

static uint32_t sdo_write_segmented(uint16_t index, uint8_t subindex,
				    const void *data, size_t size)
{
	hal_can_frame_t request;
	hal_can_frame_t response;
	size_t offset = 0u;
	uint8_t toggle = 0u;
	bool last = false;

	memset(&request, 0, sizeof(request));
	request.id = SDO_REQUEST_ID;
	request.len = 8u;
	request.data[0] = 0x21u;
	request.data[1] = (uint8_t)index;
	request.data[2] = (uint8_t)(index >> 8u);
	request.data[3] = subindex;
	put_u32(&request.data[4], (uint32_t)size);
	TEST_ASSERT_TRUE(sdo_transaction(&request, &response));
	if (response.data[0] == 0x80u) {
		return get_u32(&response.data[4]);
	}
	TEST_ASSERT_EQUAL_UINT8(0x60u, response.data[0]);
	while (!last) {
		size_t chunk = size - offset;
		uint8_t expected;

		if (chunk > 7u) {
			chunk = 7u;
		}
		last = offset + chunk == size;
		memset(&request, 0, sizeof(request));
		request.id = SDO_REQUEST_ID;
		request.len = 8u;
		request.data[0] = (uint8_t)(toggle | (last ? 0x01u : 0u) |
					    ((7u - chunk) << 1u));
		memcpy(&request.data[1], (const uint8_t *)data + offset, chunk);
		TEST_ASSERT_TRUE(sdo_transaction(&request, &response));
		if (response.data[0] == 0x80u) {
			return get_u32(&response.data[4]);
		}
		expected = (uint8_t)(0x20u | toggle);
		TEST_ASSERT_EQUAL_UINT8(expected, response.data[0]);
		offset += chunk;
		toggle ^= 0x10u;
	}
	return 0u;
}

static void test_identity_and_game_active_sdo(void)
{
	OD_entry_t *identity = OD_find(OD, IDENTITY_INDEX);
	uint32_t value = 0u;
	uint8_t active = 1u;

	TEST_ASSERT_NOT_NULL(identity);
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u32(identity, 1u, &value, true));
	TEST_ASSERT_EQUAL_UINT32(0x1234u, value);
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u32(identity, 2u, &value, true));
	TEST_ASSERT_EQUAL_UINT32(0x5678u, value);
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u32(identity, 3u, &value, true));
	TEST_ASSERT_EQUAL_UINT32(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_REV_U32, value);
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u32(identity, 4u, &value, true));
	TEST_ASSERT_EQUAL_UINT32(0x89ABCDEFul, value);

	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_expedited(GAME_ACTIVE_INDEX, 1u, &active, 1u));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_dev));
	active = 0u;
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_expedited(GAME_ACTIVE_INDEX, 1u, &active, 1u));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_dev));
	active = 2u;
	TEST_ASSERT_EQUAL_UINT32(0x06090030ul,
				 sdo_write_expedited(GAME_ACTIVE_INDEX, 1u, &active, 1u));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_dev));
}

static void test_state_changes_update_od_and_request_tpdos(void)
{
	OD_entry_t *reader = OD_find(OD, READER_STATE_INDEX);
	hal_can_frame_t frame;
	uint8_t present = 0u;
	uint8_t uid[8] = { 0 };
	static const uint8_t expected_uid[8] = { 7u, 0x04u, 0xa1u, 0xb2u,
						 0xc3u, 0xd4u, 0xe5u, 0xf6u };
	static const uint8_t expected_out[5] = { 0u, 42u, 0u, 0u, 0u };
	uint32_t level = 42u;

	rx_clear();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_bool(&s_dev, "reader", "present", true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&s_dev, "reader", "uid",
						   "04a1b2c3d4e5f6"));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(reader, 1u, &present, true));
	TEST_ASSERT_EQUAL_UINT8(1u, present);
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_value(reader, 2u, uid, sizeof(uid), true));
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_uid, uid, sizeof(uid));
	pump(10u);
	TEST_ASSERT_TRUE(rx_find_last(READER_TPDO_ID, &frame));
	TEST_ASSERT_EQUAL_UINT8(1u, frame.len);
	TEST_ASSERT_EQUAL_UINT8(1u, frame.data[0]);
	TEST_ASSERT_TRUE(rx_find_last(READER_UID_TPDO_ID, &frame));
	TEST_ASSERT_EQUAL_UINT8(8u, frame.len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_uid, frame.data, 8u);

	rx_clear();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_uint(&s_dev, "out", "level", level));
	pump(10u);
	TEST_ASSERT_TRUE(rx_find_last(OUT_TPDO_ID, &frame));
	TEST_ASSERT_EQUAL_UINT8(5u, frame.len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_out, frame.data, 5u);
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_u32(OD_find(OD, OUT_STATE_INDEX), 2u, &level, true));
	TEST_ASSERT_EQUAL_UINT32(42u, level);
}

static void test_command_trigger_queues_a_parameter_snapshot(void)
{
	uint8_t on = 1u;
	uint8_t trigger = 1u;
	uint32_t level = 37u;

	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      od_write(OUT_SET_COMMAND_INDEX, 2u, &on, sizeof(on)));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      od_write(OUT_SET_COMMAND_INDEX, 3u, &level, sizeof(level)));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      od_write(OUT_SET_COMMAND_INDEX, 1u, &trigger, sizeof(trigger)));
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
	level = 99u;
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      od_write(OUT_SET_COMMAND_INDEX, 3u, &level, sizeof(level)));
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK,
			      hq_entity_canopen_step(&s_dev, s_now + 2u));
	TEST_ASSERT_EQUAL_UINT(1u, s_handler_calls);
	TEST_ASSERT_EQUAL_STRING("out.set", s_last_command);
	TEST_ASSERT_EQUAL_UINT(2u, s_last_param_count);
	TEST_ASSERT_TRUE(s_last_params[0].as.boolean);
	TEST_ASSERT_EQUAL_UINT32(37u, s_last_params[1].as.uint_value);
}

static void test_command_queue_applies_backpressure(void)
{
	uint8_t on = 1u;
	uint8_t trigger = 1u;
	size_t index;

	for (index = 0u; index < 4u; index++) {
		TEST_ASSERT_EQUAL_INT(ODR_OK,
				      od_write(OUT_SET_COMMAND_INDEX, 2u, &on, sizeof(on)));
		TEST_ASSERT_EQUAL_INT(ODR_OK,
				      od_write(OUT_SET_COMMAND_INDEX, 1u, &trigger,
					       sizeof(trigger)));
	}
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      od_write(OUT_SET_COMMAND_INDEX, 2u, &on, sizeof(on)));
	TEST_ASSERT_EQUAL_INT(ODR_NO_RESOURCE,
			      od_write(OUT_SET_COMMAND_INDEX, 1u, &trigger,
				       sizeof(trigger)));
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK,
			      hq_entity_canopen_step(&s_dev, s_now + 2u));
	TEST_ASSERT_EQUAL_UINT(4u, s_handler_calls);
}

static uint32_t trigger_command(uint16_t index)
{
	uint8_t trigger = 1u;

	return sdo_write_expedited(index, 1u, &trigger, sizeof(trigger));
}

static void test_missing_required_parameter_aborts_the_trigger(void)
{
	uint32_t level = 5u;

	TEST_ASSERT_EQUAL_UINT32(0x08000020ul,
				 trigger_command(OUT_SET_COMMAND_INDEX));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT_SET_COMMAND_INDEX, 3u, &level,
					sizeof(level)));
	TEST_ASSERT_EQUAL_UINT32(0x08000020ul,
				 trigger_command(OUT_SET_COMMAND_INDEX));
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
}

static void test_out_of_range_parameter_aborts_the_trigger(void)
{
	uint32_t ms = 0u;
	uint8_t on = 2u;

	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT_PULSE_COMMAND_INDEX, 2u, &ms,
					sizeof(ms)));
	TEST_ASSERT_EQUAL_UINT32(0x06090030ul,
				 trigger_command(OUT_PULSE_COMMAND_INDEX));
	/* The rejected values are dropped with the command. */
	TEST_ASSERT_EQUAL_UINT32(0x08000020ul,
				 trigger_command(OUT_PULSE_COMMAND_INDEX));
	/* A byte that is not a bool. */
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT_SET_COMMAND_INDEX, 2u, &on,
					sizeof(on)));
	TEST_ASSERT_EQUAL_UINT32(0x06090030ul,
				 trigger_command(OUT_SET_COMMAND_INDEX));
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
}

static void test_value_outside_the_enum_aborts_the_trigger(void)
{
	static const char text[] = "x";
	uint8_t mode = 2u;

	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_segmented(WRITE_COMMAND_INDEX, 2u, text,
					sizeof(text)));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_segmented(WRITE_COMMAND_INDEX, 3u, text,
					sizeof(text)));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(WRITE_COMMAND_INDEX, 4u, &mode,
					sizeof(mode)));
	TEST_ASSERT_EQUAL_UINT32(0x06090030ul,
				 trigger_command(WRITE_COMMAND_INDEX));
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
}

static void test_latched_failsafe_aborts_commands_that_drive_outputs(void)
{
	static const char text[] = "x";
	uint8_t on = 1u;
	uint32_t ms = 10u;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT_SET_COMMAND_INDEX, 2u, &on,
					sizeof(on)));
	TEST_ASSERT_EQUAL_UINT32(0x08000022ul,
				 trigger_command(OUT_SET_COMMAND_INDEX));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_expedited(OUT_PULSE_COMMAND_INDEX, 2u, &ms,
					sizeof(ms)));
	TEST_ASSERT_EQUAL_UINT32(0x08000022ul,
				 trigger_command(OUT_PULSE_COMMAND_INDEX));
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);

	/* A command that drives no output stays allowed. */
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_segmented(WRITE_COMMAND_INDEX, 2u, text,
					sizeof(text)));
	TEST_ASSERT_EQUAL_UINT32(
		0u, sdo_write_segmented(WRITE_COMMAND_INDEX, 3u, text,
					sizeof(text)));
	TEST_ASSERT_EQUAL_UINT32(0u, trigger_command(WRITE_COMMAND_INDEX));
	TEST_ASSERT_EQUAL_UINT(1u, s_handler_calls);
}

static void test_reset_object_clears_the_latch_in_step(void)
{
	uint8_t value = 0u;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      od_write(RESET_INDEX, 1u, &value, sizeof(value)));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_dev));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK,
			      hq_entity_canopen_step(&s_dev, s_now + 2u));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_dev));
}

static void test_commands_abort_while_the_node_is_not_operational(void)
{
	uint8_t on = 1u;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&s_dev));
	send_nmt(0x80u); /* enter pre-operational */
	TEST_ASSERT_EQUAL_UINT32(
		0x08000021ul,
		sdo_write_expedited(OUT_SET_COMMAND_INDEX, 2u, &on, sizeof(on)));
	TEST_ASSERT_EQUAL_UINT32(0x08000021ul,
				 trigger_command(OUT_SET_COMMAND_INDEX));
	TEST_ASSERT_EQUAL_UINT32(0x08000021ul, trigger_command(RESET_INDEX));
	pump(4u);
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&s_dev));

	send_nmt(0x01u);
	TEST_ASSERT_EQUAL_UINT32(0u, trigger_command(RESET_INDEX));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&s_dev));
}

static void test_parameter_sdo_success_readback_and_rejection_abort(void)
{
	hq_entity_value_t value;
	uint32_t number = 9u;
	uint32_t od_number = 0u;
	char long_label[41];
	char readback[257] = { 0 };
	OD_entry_t *label = OD_find(OD, LABEL_PARAMETER_INDEX);
	OD_IO_t io;
	OD_size_t count = 0u;

	memset(long_label, 'x', sizeof(long_label) - 1u);
	long_label[sizeof(long_label) - 1u] = '\0';
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_expedited(THRESHOLD_PARAMETER_INDEX, 1u,
						     &number, sizeof(number)));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "threshold", &value));
	TEST_ASSERT_EQUAL_UINT32(9u, value.as.uint_value);
	number = 0u;
	TEST_ASSERT_EQUAL_UINT32(0x06090030ul,
				 sdo_write_expedited(THRESHOLD_PARAMETER_INDEX, 1u,
						     &number, sizeof(number)));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "threshold", &value));
	TEST_ASSERT_EQUAL_UINT32(9u, value.as.uint_value);
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_u32(OD_find(OD, THRESHOLD_PARAMETER_INDEX), 1u,
					 &od_number, true));
	TEST_ASSERT_EQUAL_UINT32(9u, od_number);

	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     long_label, sizeof(long_label)));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(long_label, value.as.string);
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_getSub(label, 1u, &io, false));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      io.read(&io.stream, readback, sizeof(readback), &count));
	TEST_ASSERT_EQUAL_STRING(long_label, readback);

	/* One byte more than the contract's max_length aborts the write. */
	{
		char too_long[66];

		memset(too_long, 'y', sizeof(too_long) - 1u);
		too_long[sizeof(too_long) - 1u] = '\0';
		TEST_ASSERT_TRUE(sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     too_long,
						     sizeof(too_long)) != 0u);
		TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
				      hq_entity_param_get(&s_dev, NULL, "label",
							  &value));
		TEST_ASSERT_EQUAL_STRING(long_label, value.as.string);
	}
}

static void test_string_parameter_writes_are_copied_into_the_runtime(void)
{
	static const char alpha[] = "alpha";
	static const char beta[] = "beta";
	hq_entity_value_t value;
	const char *adopted;
	char readback[HANDLER_STRING_CAPACITY] = { 0 };
	OD_IO_t io;
	OD_size_t count = 0u;

	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     alpha, sizeof(alpha)));
	TEST_ASSERT_EQUAL_UINT(1u, s_save_calls);
	TEST_ASSERT_EQUAL_UINT(1u, s_param_change_calls);
	TEST_ASSERT_EQUAL_STRING(alpha, s_saved_label);
	TEST_ASSERT_EQUAL_STRING(alpha, s_changed_label);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(alpha, value.as.string);
	adopted = value.as.string;

	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     alpha, sizeof(alpha)));
	TEST_ASSERT_EQUAL_UINT(1u, s_save_calls);
	TEST_ASSERT_EQUAL_UINT(1u, s_param_change_calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(alpha, value.as.string);
	TEST_ASSERT_TRUE(value.as.string == adopted);

	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     beta, sizeof(beta)));
	TEST_ASSERT_EQUAL_UINT(2u, s_save_calls);
	TEST_ASSERT_EQUAL_UINT(2u, s_param_change_calls);
	TEST_ASSERT_EQUAL_STRING(beta, s_saved_label);
	TEST_ASSERT_EQUAL_STRING(beta, s_changed_label);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(beta, value.as.string);
	/* The value changes in place: no buffer of the adapter is adopted. */
	TEST_ASSERT_TRUE(value.as.string == adopted);
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_getSub(OD_find(OD, LABEL_PARAMETER_INDEX), 1u, &io, false));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      io.read(&io.stream, readback, sizeof(readback), &count));
	TEST_ASSERT_EQUAL_STRING(beta, readback);
}

static void test_stop_keeps_strings_and_restart_is_safe(void)
{
	static const char before[] = "before";
	static const char after[] = "after";
	hq_entity_value_t value;

	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     before, sizeof(before)));

	hq_entity_canopen_stop(&s_dev);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(before, value.as.string);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&s_dev, "reader", "uid", &value));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK, start_adapter(NODE_ID));
	start_nmt();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(before, value.as.string);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(LABEL_PARAMETER_INDEX, 1u,
						     after, sizeof(after)));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&s_dev, NULL, "label", &value));
	TEST_ASSERT_EQUAL_STRING(after, value.as.string);
	TEST_ASSERT_EQUAL_STRING(after, s_saved_label);
	TEST_ASSERT_EQUAL_STRING(after, s_changed_label);
}

static void test_node_id_is_applied_at_start(void)
{
	const uint8_t other = NODE_ID + 1u;
	uint32_t cob_id = 0u;
	uint8_t server = 0u;

	TEST_ASSERT_EQUAL_UINT(
		HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_DEFAULT_NODE_ID, NODE_ID);
	hq_entity_canopen_stop(&s_dev);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_ERR_INVALID_ARGUMENT,
			      start_adapter(0u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK, start_adapter(other));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_u32(OD_ENTRY_H1800, 1u, &cob_id, true));
	TEST_ASSERT_EQUAL_UINT32(
		(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_ENTITY_READER_TPDO_COB_ID_BASE +
		 other),
		cob_id);
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_u8(OD_ENTRY_H1280, 3u, &server, true));
	TEST_ASSERT_EQUAL_UINT8(other, server);

	/* A later start with another node ID re-derives from the base. */
	hq_entity_canopen_stop(&s_dev);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK, start_adapter(NODE_ID));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_u32(OD_ENTRY_H1800, 1u, &cob_id, true));
	TEST_ASSERT_EQUAL_UINT32(
		(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_ENTITY_READER_TPDO_COB_ID_BASE +
		 NODE_ID),
		cob_id);
}

static void test_string_command_arrives_over_segmented_sdo(void)
{
	static const char key[] = "key";
	char value[41];
	uint8_t trigger = 1u;

	memset(value, 'v', sizeof(value) - 1u);
	value[sizeof(value) - 1u] = '\0';
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(WRITE_COMMAND_INDEX, 2u,
						     key, sizeof(key)));
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_segmented(WRITE_COMMAND_INDEX, 3u,
						     value, sizeof(value)));
	TEST_ASSERT_EQUAL_UINT(0u, s_handler_calls);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_expedited(WRITE_COMMAND_INDEX, 1u,
						     &trigger, sizeof(trigger)));
	TEST_ASSERT_EQUAL_UINT(1u, s_handler_calls);
	TEST_ASSERT_EQUAL_STRING("write", s_last_command);
	TEST_ASSERT_EQUAL_UINT(2u, s_last_param_count);
	TEST_ASSERT_EQUAL_STRING(key, s_last_params[0].as.string);
	TEST_ASSERT_EQUAL_STRING(value, s_last_params[1].as.string);
}

static void assert_uid_object(uint8_t length, uint8_t first)
{
	uint8_t wire[8];

	memset(wire, 0xFF, sizeof(wire));
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_value(OD_find(OD, READER_STATE_INDEX), 2u, wire,
					   sizeof(wire), true));
	TEST_ASSERT_EQUAL_UINT8(length, wire[0]);
	TEST_ASSERT_EQUAL_UINT8(first, wire[1]);
}

static void test_four_byte_uid_reaches_the_dictionary(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&s_dev, "reader", "uid",
						   "04a1b2c3"));
	s_now += 2u;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK,
			      hq_entity_canopen_step(&s_dev, s_now));
	assert_uid_object(4u, 0x04u);
}

static void test_ten_byte_uid_is_refused_and_counted(void)
{
	hq_entity_value_t data = { .id = "uid", .type = HQ_ENTITY_VALUE_STRING,
				   .as.string = "0102030405060708090a" };
	uint8_t sequence = 9u;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&s_dev, "reader", "uid",
						   "04a1b2c3"));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&s_dev, "reader", "uid",
						   data.as.string));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_detected", &data,
					     1u));
	s_now += 2u;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_OK,
			      hq_entity_canopen_step(&s_dev, s_now));
	/* Nothing of it is kept, neither as state nor as an event. */
	assert_uid_object(0u, 0u);
	TEST_ASSERT_EQUAL_INT(ODR_OK,
			      OD_get_u8(OD_find(OD, READER_EVENT_INDEX), 1u,
					&sequence, true));
	TEST_ASSERT_EQUAL_UINT8(0u, sequence);
	TEST_ASSERT_EQUAL_UINT32(1u, hq_entity_canopen_rejected_uids(&s_dev));
}

static void test_event_records_have_typed_data_and_incremented_sequence(void)
{
	OD_entry_t *record = OD_find(OD, READER_EVENT_INDEX);
	hq_entity_value_t data = { .id = "uid", .type = HQ_ENTITY_VALUE_STRING,
				   .as.string = "04a1b2" };
	uint8_t sequence = 0u;
	uint8_t code = 0u;
	uint8_t payload[8] = { 0 };
	static const uint8_t expected[8] = { 3u, 0x04u, 0xa1u, 0xb2u };

	TEST_ASSERT_NOT_NULL(s_dev.desc->entities[0].event_descriptions);
	TEST_ASSERT_EQUAL_UINT(1u, s_dev.desc->entities[0].event_descriptions[0].data_count);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_detected", &data, 1u));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 1u, &sequence, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 2u, &code, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_value(record, 3u, payload, 8u, true));
	TEST_ASSERT_EQUAL_UINT8(1u, sequence);
	TEST_ASSERT_EQUAL_UINT8(1u, code);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, payload, 8u);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_removed", NULL, 0u));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 1u, &sequence, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 2u, &code, true));
	memset(payload, 0xFF, sizeof(payload));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_value(record, 3u, payload, 8u, true));
	TEST_ASSERT_EQUAL_UINT8(2u, sequence);
	TEST_ASSERT_EQUAL_UINT8(2u, code);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected + 4, payload, 4u);
}

static void test_rejected_event_leaves_record_untouched(void)
{
	OD_entry_t *record = OD_find(OD, READER_EVENT_INDEX);
	hq_entity_value_t valid = { .id = "uid", .type = HQ_ENTITY_VALUE_STRING,
				    .as.string = "04a1b2" };
	hq_entity_value_t invalid = { .id = "uid", .type = HQ_ENTITY_VALUE_UINT,
				      .as.uint_value = 9u };
	static const uint8_t expected_payload[8] = { 3u, 0x04u, 0xa1u, 0xb2u };
	uint8_t sequence = 0u;
	uint8_t code = 0u;
	uint8_t payload[8] = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_detected", &valid, 1u));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 1u, &sequence, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 2u, &code, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_value(record, 3u, payload, 8u, true));
	TEST_ASSERT_EQUAL_UINT8(1u, sequence);
	TEST_ASSERT_EQUAL_UINT8(1u, code);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_payload, payload, 8u);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_detected", &invalid, 1u));
	s_now += 2u;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_ERR_OD,
			      hq_entity_canopen_step(&s_dev, s_now));
	sequence = 0u;
	code = 0u;
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 1u, &sequence, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 2u, &code, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_value(record, 3u, payload, 8u, true));
	TEST_ASSERT_EQUAL_UINT8(1u, sequence);
	TEST_ASSERT_EQUAL_UINT8(1u, code);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_payload, payload, 8u);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_detected", NULL, 0u));
	s_now += 2u;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_CANOPEN_ERR_OD,
			      hq_entity_canopen_step(&s_dev, s_now));
	sequence = 0u;
	code = 0u;
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 1u, &sequence, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(record, 2u, &code, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_value(record, 3u, payload, 8u, true));
	TEST_ASSERT_EQUAL_UINT8(1u, sequence);
	TEST_ASSERT_EQUAL_UINT8(1u, code);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_payload, payload, 8u);
}

/* ---- event FIFO --------------------------------------------------------- */

#define FIFO_INDEX HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_EVENT_FIFO_INDEX
#define FIFO_TPDO_ID \
	(HQ_CONTRACT_HQ_ENTITY_CANOPEN_TEST_CANOPEN_EVENT_FIFO_TPDO_COB_ID_BASE + NODE_ID)
#define FIFO_DEPTH 8u

static void emit_tag(unsigned int number)
{
	char uid[3];
	hq_entity_value_t data = { .id = "uid", .type = HQ_ENTITY_VALUE_STRING,
				   .as.string = uid };

	(void)snprintf(uid, sizeof(uid), "%02x", number);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&s_dev, "reader", "tag_detected",
					     &data, 1u));
}

static uint32_t fifo_u32(uint8_t subindex)
{
	uint32_t value = 0u;

	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u32(OD_find(OD, FIFO_INDEX),
						 subindex, &value, true));
	return value;
}

static void fifo_acknowledge(uint32_t seq)
{
	uint8_t data[4];

	put_u32(data, seq);
	TEST_ASSERT_EQUAL_UINT32(0u,
				 sdo_write_expedited(FIFO_INDEX, 6u, data, 4u));
}

/* The oldest record holds the tag_detected number @p number. */
static void expect_oldest_tag(uint32_t seq, unsigned int number)
{
	uint8_t data[8] = { 0 };
	const uint8_t expected[8] = { 1u, (uint8_t)number };
	uint8_t entity = 0xFFu;
	uint8_t code = 0u;
	uint8_t length = 0u;
	OD_entry_t *fifo = OD_find(OD, FIFO_INDEX);

	TEST_ASSERT_EQUAL_UINT32(seq, fifo_u32(1u));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(fifo, 2u, &entity, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(fifo, 3u, &code, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u8(fifo, 4u, &length, true));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_value(fifo, 5u, data, 8u, true));
	TEST_ASSERT_EQUAL_UINT8(0u, entity);
	TEST_ASSERT_EQUAL_UINT8(1u, code);
	TEST_ASSERT_EQUAL_UINT8(8u, length);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, data, 8u);
}

static void test_events_of_one_step_are_delivered_in_order(void)
{
	hal_can_frame_t frame;
	unsigned int number;

	TEST_ASSERT_EQUAL_UINT32(0u, fifo_u32(1u));
	rx_clear();
	for (number = 1u; number <= FIFO_DEPTH; number++) {
		emit_tag(number);
	}
	pump(10u);
	TEST_ASSERT_TRUE(rx_find_last(FIFO_TPDO_ID, &frame));
	TEST_ASSERT_EQUAL_UINT8(6u, frame.len);
	TEST_ASSERT_EQUAL_UINT32(FIFO_DEPTH, get_u32(frame.data));
	TEST_ASSERT_EQUAL_UINT8(0u, frame.data[4]);
	for (number = 1u; number <= FIFO_DEPTH; number++) {
		expect_oldest_tag(number, number);
		fifo_acknowledge(number);
	}
	TEST_ASSERT_EQUAL_UINT32(0u, fifo_u32(1u));
	TEST_ASSERT_EQUAL_UINT32(FIFO_DEPTH, fifo_u32(7u));
	TEST_ASSERT_EQUAL_UINT32(0u, hq_entity_canopen_events_lost(&s_dev));
}

static void test_full_event_fifo_counts_the_lost_events(void)
{
	hal_can_frame_t frame;
	unsigned int number;
	uint16_t lost = 0u;

	for (number = 1u; number <= FIFO_DEPTH + 2u; number++) {
		emit_tag(number);
	}
	pump(10u);
	TEST_ASSERT_EQUAL_UINT32(2u, hq_entity_canopen_events_lost(&s_dev));
	TEST_ASSERT_EQUAL_INT(ODR_OK, OD_get_u16(OD_find(OD, FIFO_INDEX), 8u,
						 &lost, true));
	TEST_ASSERT_EQUAL_UINT16(2u, lost);
	TEST_ASSERT_TRUE(rx_find_last(FIFO_TPDO_ID, &frame));
	TEST_ASSERT_EQUAL_UINT32(FIFO_DEPTH, get_u32(frame.data));
	TEST_ASSERT_EQUAL_UINT8(2u, frame.data[4]);
	/* The oldest records stay; a freed place takes the next event. */
	expect_oldest_tag(1u, 1u);
	fifo_acknowledge(1u);
	emit_tag(20u);
	for (number = 2u; number <= FIFO_DEPTH; number++) {
		fifo_acknowledge(number);
	}
	expect_oldest_tag(FIFO_DEPTH + 1u, 20u);
}

static void test_acknowledge_of_a_wrong_seq_is_ignored(void)
{
	emit_tag(1u);
	emit_tag(2u);
	fifo_acknowledge(0u);
	fifo_acknowledge(2u);
	fifo_acknowledge(77u);
	expect_oldest_tag(1u, 1u);
	fifo_acknowledge(1u);
	expect_oldest_tag(2u, 2u);
	fifo_acknowledge(2u);
	fifo_acknowledge(2u);
	TEST_ASSERT_EQUAL_UINT32(0u, fifo_u32(1u));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_identity_and_game_active_sdo);
	RUN_TEST(test_state_changes_update_od_and_request_tpdos);
	RUN_TEST(test_command_trigger_queues_a_parameter_snapshot);
	RUN_TEST(test_command_queue_applies_backpressure);
	RUN_TEST(test_missing_required_parameter_aborts_the_trigger);
	RUN_TEST(test_out_of_range_parameter_aborts_the_trigger);
	RUN_TEST(test_value_outside_the_enum_aborts_the_trigger);
	RUN_TEST(test_latched_failsafe_aborts_commands_that_drive_outputs);
	RUN_TEST(test_reset_object_clears_the_latch_in_step);
	RUN_TEST(test_commands_abort_while_the_node_is_not_operational);
	RUN_TEST(test_parameter_sdo_success_readback_and_rejection_abort);
	RUN_TEST(test_string_parameter_writes_are_copied_into_the_runtime);
	RUN_TEST(test_stop_keeps_strings_and_restart_is_safe);
	RUN_TEST(test_node_id_is_applied_at_start);
	RUN_TEST(test_string_command_arrives_over_segmented_sdo);
	RUN_TEST(test_event_records_have_typed_data_and_incremented_sequence);
	RUN_TEST(test_rejected_event_leaves_record_untouched);
	RUN_TEST(test_four_byte_uid_reaches_the_dictionary);
	RUN_TEST(test_ten_byte_uid_is_refused_and_counted);
	RUN_TEST(test_events_of_one_step_are_delivered_in_order);
	RUN_TEST(test_full_event_fifo_counts_the_lost_events);
	RUN_TEST(test_acknowledge_of_a_wrong_seq_is_ignored);
	return UNITY_END();
}
