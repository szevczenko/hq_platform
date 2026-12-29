#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_gateway.h"

#include "er_gateway.h"
#include "er_gateway_child.h"
#include "hal_posix_can.h"
#include "hq_can_gateway_table.h"
#include "integration_stub.h"
#include "osal_task.h"
#include "unity.h"

#define BUS "loop:er_gateway_child"
#define NODE_ID 1u
#define NODE2_ID 2u
#define PRODUCT_CODE 0x12345678u
#define REVISION 0x00000102u
#define SERIAL 0x1234abcdu
#define SERIAL2 0x89abcdefu
#define CHILD_ID "node-1234abcd"
#define CHILD2_ID "node-89abcdef"
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

/* Event data of the hand-made table: six characters. */
#define UID_TEXT_SIZE 6u
/* What the gateway adds to the data of an event of the first boot. */
#define EVENT_ID(seq) ",\"event_id\":\"" CHILD_ID "-0000b001-" seq "\"}"
#define FAKE_BOOT_ID 0x0000b001u
#define FAKE_FIFO_MAX 16u
#define FIFO_TPDO_BASE 0x480u

static const hq_can_gateway_tpdo_field_t s_state_fields[] = {
	{ .entity = "out1", .field = "on", .type = HQ_CAN_GATEWAY_VALUE_BOOL,
	  .offset = 0u, .size = 1u, .sdo_index = 0x2100u, .sdo_subindex = 1u },
	{ .entity = "out1", .field = "level", .type = HQ_CAN_GATEWAY_VALUE_UINT,
	  .offset = 1u, .size = 4u, .sdo_index = 0x2100u, .sdo_subindex = 2u },
};
static const hq_can_gateway_tpdo_field_t s_event_data_fields[] = {
	{ .entity = "reader", .field = "uid", .type = HQ_CAN_GATEWAY_VALUE_STRING,
	  .offset = 0u, .size = UID_TEXT_SIZE },
};
static const hq_can_gateway_tpdo_t s_state_tpdo = {
	.number = 1u, .cob_id_base = 0x180u, .size = 5u,
	.fields = s_state_fields, .field_count = ARRAY_SIZE(s_state_fields),
};
static const hq_can_gateway_tpdo_field_t s_sdo_range_fields[] = {
	{ .entity = "out1", .field = "on", .type = HQ_CAN_GATEWAY_VALUE_BOOL,
	  .offset = 0u, .size = 1u },
	{ .entity = "out1", .field = "level", .type = HQ_CAN_GATEWAY_VALUE_UINT,
	  .offset = 1u, .size = 4u },
};
/* Deliberately misconfigured base inside the SDO COB-ID range: the child
 * path must skip those frames instead of decoding them as state. */
static const hq_can_gateway_tpdo_t s_sdo_range_tpdo = {
	.number = 3u, .cob_id_base = 0x580u, .size = 8u,
	.fields = s_sdo_range_fields, .field_count = ARRAY_SIZE(s_sdo_range_fields),
};
static const hq_can_gateway_tpdo_t *const s_tpdos[] = {
	&s_state_tpdo, &s_sdo_range_tpdo,
};
static const hq_can_gateway_event_t s_tag_detected = {
	.entity_index = 1u, .entity = "reader", .name = "tag_detected",
	.code = 1u,
	.fields = s_event_data_fields, .field_count = ARRAY_SIZE(s_event_data_fields),
};
static const hq_can_gateway_event_t s_tag_removed = {
	.entity_index = 1u, .entity = "reader", .name = "tag_removed",
	.code = 2u,
};
static const hq_can_gateway_event_t *const s_events[] = {
	&s_tag_detected, &s_tag_removed,
};
static const hq_can_gateway_field_t s_set_params[] = {
	{ .name = "on", .type = HQ_CAN_GATEWAY_VALUE_BOOL, .size = 1u,
	  .subindex = 2u, .required = true },
	{ .name = "level", .type = HQ_CAN_GATEWAY_VALUE_UINT, .size = 4u,
	  .subindex = 3u },
};
static const hq_can_gateway_field_t s_pulse_params[] = {
	{ .name = "ms", .type = HQ_CAN_GATEWAY_VALUE_UINT, .size = 4u,
	  .subindex = 2u, .required = true },
};
static const hq_can_gateway_command_t s_commands[] = {
	{ .wire_name = "out1.set", .index = 0x2200u, .params = s_set_params,
	  .param_count = ARRAY_SIZE(s_set_params) },
	{ .wire_name = "out1.pulse", .index = 0x2201u, .params = s_pulse_params,
	  .param_count = ARRAY_SIZE(s_pulse_params) },
};
static const char *const s_failsafe_values[] = { "off", "on", "hold" };
static const hq_can_gateway_parameter_t s_parameters[] = {
	{ .wire_name = "out1.invert", .index = 0x2300u,
	  .field = { .name = "invert", .type = HQ_CAN_GATEWAY_VALUE_BOOL,
		     .size = 1u, .subindex = 1u } },
	{ .wire_name = "out1.failsafe", .index = 0x2301u,
	  .field = { .name = "failsafe", .type = HQ_CAN_GATEWAY_VALUE_ENUM,
		     .size = 1u, .subindex = 1u,
		     .enum_values = s_failsafe_values,
		     .enum_value_count = ARRAY_SIZE(s_failsafe_values) } },
};
static const hq_can_gateway_device_t s_devices[] = {
	{
		.product_code = PRODUCT_CODE,
		.revision = REVISION,
		.device_type = "er_test_node",
		.meta_entities_json = "[{\"id\":\"out1\",\"type\":\"output\"},"
				      "{\"id\":\"reader\",\"type\":\"rfid_reader\"}]",
		.tpdos = s_tpdos,
		.tpdo_count = ARRAY_SIZE(s_tpdos),
		.event_fifo_cob_id_base = FIFO_TPDO_BASE,
		.commands = s_commands,
		.command_count = ARRAY_SIZE(s_commands),
		.parameters = s_parameters,
		.parameter_count = ARRAY_SIZE(s_parameters),
		.events = s_events,
		.event_count = ARRAY_SIZE(s_events),
	},
};

static hq_can_t s_node_can;
static hq_can_t s_gateway_can;
static hq_can_consumer_t s_fake_consumer;
static hq_can_consumer_t s_fake2_consumer;
static er_gateway_t s_gateway;
static hq_entity_t s_entity;
static hq_entity_value_t
	s_entity_storage[HQ_CONTRACT_ER_GATEWAY_STORAGE_COUNT];
static uint32_t s_identity[5];
static uint32_t s_identity2[5];
static atomic_uint s_now_ms;
static atomic_uint s_nmt_starts;
static atomic_bool s_block_identity_sdo;
static atomic_bool s_early_tpdos;
static atomic_bool s_block_event_sdo;
static atomic_bool s_block_ack;
static atomic_bool s_block_initial_sdo;
static atomic_bool s_initial_uid_empty;
static atomic_uint s_initial_on;
static atomic_uint s_initial_level;
/* The event FIFO of the fake node, filled by the test and read by the CAN
 * receive task. */
typedef struct {
	uint32_t seq;
	uint8_t entity;
	uint8_t code;
	uint8_t length;
	uint8_t data[8];
} fake_event_t;
static pthread_mutex_t s_fifo_lock = PTHREAD_MUTEX_INITIALIZER;
static fake_event_t s_fifo[FAKE_FIFO_MAX];
static size_t s_fifo_count;
static uint32_t s_fifo_seq;
static uint32_t s_fifo_boot;
static uint16_t s_fifo_lost;
/* Uploads of the FIFO object by subindex, and accepted acknowledges. */
static atomic_uint s_event_sdo_reads[10];
static atomic_uint s_fifo_acks;
static atomic_uint s_state_sdo_reads[3];
static uint16_t s_fake_sdo_index;
static uint8_t s_fake_sdo_subindex;
static uint8_t s_fake_sdo_size;

#define COMMAND_WRITES_MAX 16u
typedef struct {
	uint16_t index;
	uint8_t subindex;
	uint8_t size;
	uint8_t node_id;
	uint8_t data[4];
} command_write_t;
static command_write_t s_command_writes[COMMAND_WRITES_MAX];
static atomic_uint s_command_write_count;
static atomic_uint s_command_abort_code;
static atomic_bool s_block_command_sdo;
/* The game flag of each fake node: set by an answered write of 0x2001. */
static atomic_uint s_node_game[3];

/* One node id per table slot, spread over 1..31; the last one is the highest. */
static const uint8_t s_spread_ids[] = { 1u, 4u, 9u, 13u, 18u, 22u, 27u, 31u };
static uint32_t s_spread_identity[5];
static unsigned int s_spread_node_id;

static uint32_t fake_now(void *context)
{
	(void)context;
	return atomic_load(&s_now_ms);
}

static void put_le(uint8_t *data, size_t width, uint32_t value)
{
	size_t index;

	for (index = 0u; index < width; index++) {
		data[index] = (uint8_t)(value >> (index * 8u));
	}
}

/* The object dictionary of the event FIFO, as docs/CAN.md describes it. */
static size_t fake_fifo_value(uint8_t subindex, uint8_t *data)
{
	static const fake_event_t none;
	const fake_event_t *head;
	size_t size = 0u;

	pthread_mutex_lock(&s_fifo_lock);
	head = s_fifo_count > 0u ? &s_fifo[0] : &none;
	switch (subindex) {
	case 1u:
		put_le(data, size = 4u, head->seq);
		break;
	case 2u:
		put_le(data, size = 1u, head->entity);
		break;
	case 3u:
		put_le(data, size = 1u, head->code);
		break;
	case 4u:
		put_le(data, size = 1u, head->length);
		break;
	case 5u:
		memcpy(data, head->data, size = sizeof(head->data));
		break;
	case 8u:
		put_le(data, size = 2u, s_fifo_lost);
		break;
	case 9u:
		put_le(data, size = 4u, s_fifo_boot);
		break;
	default:
		break;
	}
	pthread_mutex_unlock(&s_fifo_lock);
	return size;
}

static void fake_fifo_acknowledge(uint32_t seq)
{
	pthread_mutex_lock(&s_fifo_lock);
	if (s_fifo_count > 0u && s_fifo[0].seq == seq) {
		s_fifo_count--;
		memmove(&s_fifo[0], &s_fifo[1], s_fifo_count * sizeof(s_fifo[0]));
		atomic_fetch_add(&s_fifo_acks, 1u);
	}
	pthread_mutex_unlock(&s_fifo_lock);
}

static size_t fake_fifo_count(void)
{
	size_t count;

	pthread_mutex_lock(&s_fifo_lock);
	count = s_fifo_count;
	pthread_mutex_unlock(&s_fifo_lock);
	return count;
}

static size_t fake_sdo_value(uint16_t index, uint8_t subindex, uint8_t *data,
			     const uint32_t *identity)
{
	size_t offset;

	if (index == 0x2100u && subindex >= 1u && subindex <= 2u) {
		if (identity[2] == PRODUCT_CODE) {
			if (subindex == 1u) {
				data[0] = (uint8_t)atomic_load(&s_initial_on);
				return 1u;
			}
			uint32_t level = (uint32_t)atomic_load(&s_initial_level);

			for (offset = 0u; offset < 4u; offset++) {
				data[offset] = (uint8_t)(level >> (offset * 8u));
			}
			return 4u;
		}
		if (identity[2] == hq_can_gateway_table[1].product_code) {
			static const uint8_t uid[8] = { 4u, 0x04u, 0xa1u, 0xb2u,
							0xc3u };

			if (subindex == 1u) {
				data[0] = 1u;
				return 1u;
			}
			/* Length and raw bytes; all zero without a tag. */
			memset(data, 0, sizeof(uid));
			if (!atomic_load(&s_initial_uid_empty)) {
				memcpy(data, uid, sizeof(uid));
			}
			return sizeof(uid);
		}
	}
	if (index == 0x2004u) {
		return fake_fifo_value(subindex, data);
	}
	return 0u;
}

static void fake_node_on_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user)
{
	unsigned int node_id = (unsigned int)(uintptr_t)user;
	const uint32_t *identity;

	if (node_id == s_spread_node_id) {
		s_spread_identity[1] = 0x33333333u;
		s_spread_identity[2] = PRODUCT_CODE;
		s_spread_identity[3] = REVISION;
		s_spread_identity[4] = 0x1000u + node_id;
		identity = s_spread_identity;
	} else if (node_id == NODE_ID) {
		identity = s_identity;
	} else if (node_id == NODE2_ID) {
		identity = s_identity2;
	} else {
		return;
	}
	if (frame->id == ER_ID_NMT && frame->len == 2u &&
	    frame->data[0] == ER_NMT_CMD_START &&
	    (frame->data[1] == 0u || frame->data[1] == node_id)) {
		atomic_fetch_add(&s_nmt_starts, 1u);
		if (atomic_load(&s_early_tpdos)) {
			static const uint8_t state[] = { 1u, 0x2cu, 0x01u, 0u, 0u };
			static const uint8_t event[] = { 4u, 1u, 'O', 'L', 'D', '1', '2', '3' };
			hal_can_frame_t early = { 0 };

			early.id = 0x180u + node_id;
			early.len = sizeof(state);
			memcpy(early.data, state, sizeof(state));
			(void)hq_can_send(can, &early, 0u);
			early.id = 0x280u + node_id;
			early.len = sizeof(event);
			memcpy(early.data, event, sizeof(event));
			(void)hq_can_send(can, &early, 0u);
		}
	} else if (frame->id == 0x600u + node_id && frame->len == 8u &&
		   frame->data[0] == 0x40u && frame->data[1] == 0x18u &&
		   frame->data[2] == 0x10u && frame->data[3] >= 1u &&
		   frame->data[3] <= 4u) {
		uint8_t subindex = frame->data[3];
		uint32_t value = identity[subindex];
		hal_can_frame_t response = { 0 };

		if (atomic_load(&s_block_identity_sdo)) {
			return;
		}

		response.id = 0x580u + node_id;
		response.len = 8u;
		response.data[0] = 0x43u;
		response.data[1] = 0x18u;
		response.data[2] = 0x10u;
		response.data[3] = subindex;
		response.data[4] = (uint8_t)value;
		response.data[5] = (uint8_t)(value >> 8);
		response.data[6] = (uint8_t)(value >> 16);
		response.data[7] = (uint8_t)(value >> 24);
		(void)hq_can_send(can, &response, 0u);
	} else if (frame->id == 0x600u + node_id && frame->len == 8u &&
		   frame->data[0] == 0x40u) {
		uint16_t index = (uint16_t)frame->data[1] |
				 ((uint16_t)frame->data[2] << 8);
		uint8_t subindex = frame->data[3];
		uint8_t data[8] = { 0 };
		size_t size;

		if ((atomic_load(&s_block_initial_sdo) && index == 0x2100u) ||
		    (atomic_load(&s_block_event_sdo) && index == 0x2004u)) {
			return;
		}
		size = fake_sdo_value(index, subindex, data, identity);
		if (size > 0u) {
			hal_can_frame_t response = { 0 };

			s_fake_sdo_index = index;
			s_fake_sdo_subindex = subindex;
			s_fake_sdo_size = (uint8_t)size;
			if (index == 0x2100u) {
				atomic_fetch_add(&s_state_sdo_reads[subindex], 1u);
			} else {
				atomic_fetch_add(&s_event_sdo_reads[subindex], 1u);
			}
			response.id = 0x580u + node_id;
			response.len = 8u;
			response.data[1] = frame->data[1];
			response.data[2] = frame->data[2];
			response.data[3] = subindex;
			if (size <= 4u) {
				response.data[0] = 0x43u | (uint8_t)((4u - size) << 2);
				memcpy(&response.data[4], data, size);
			} else {
				response.data[0] = 0x41u;
				response.data[4] = (uint8_t)size;
			}
			(void)hq_can_send(can, &response, 0u);
		}
	} else if (frame->id == 0x600u + node_id && frame->len == 8u &&
		   (frame->data[0] & 0xe0u) == 0x20u) {
		uint16_t index = (uint16_t)frame->data[1] |
				 ((uint16_t)frame->data[2] << 8);

		if (index == 0x2004u && frame->data[3] == 6u) {
			hal_can_frame_t response = { 0 };

			if (atomic_load(&s_block_ack)) {
				return;
			}
			fake_fifo_acknowledge((uint32_t)frame->data[4] |
					      ((uint32_t)frame->data[5] << 8) |
					      ((uint32_t)frame->data[6] << 16) |
					      ((uint32_t)frame->data[7] << 24));
			response.id = 0x580u + node_id;
			response.len = 8u;
			response.data[0] = 0x60u;
			response.data[1] = frame->data[1];
			response.data[2] = frame->data[2];
			response.data[3] = frame->data[3];
			(void)hq_can_send(can, &response, 0u);
		} else if (index == 0x2001u ||
			   (index >= 0x2200u && index < 0x2400u)) {
			unsigned int position = atomic_load(&s_command_write_count);
			command_write_t recorded;
			hal_can_frame_t response = { 0 };
			uint32_t abort_code = atomic_load(&s_command_abort_code);

			memset(&recorded, 0, sizeof(recorded));
			recorded.index = index;
			recorded.subindex = frame->data[3];
			recorded.node_id = (uint8_t)node_id;
			if ((frame->data[0] & 0x02u) != 0u) {
				recorded.size = (uint8_t)(4u - ((frame->data[0] >> 2) & 3u));
				memcpy(recorded.data, &frame->data[4], recorded.size);
			}
			if (position < COMMAND_WRITES_MAX) {
				s_command_writes[position] = recorded;
			}
			atomic_store(&s_command_write_count, position + 1u);
			if (atomic_load(&s_block_command_sdo)) {
				return;
			}
			response.id = 0x580u + node_id;
			response.len = 8u;
			response.data[1] = frame->data[1];
			response.data[2] = frame->data[2];
			response.data[3] = frame->data[3];
			if (abort_code != 0u) {
				response.data[0] = 0x80u;
				response.data[4] = (uint8_t)abort_code;
				response.data[5] = (uint8_t)(abort_code >> 8);
				response.data[6] = (uint8_t)(abort_code >> 16);
				response.data[7] = (uint8_t)(abort_code >> 24);
			} else {
				response.data[0] = 0x60u;
				if (index == 0x2001u && node_id <= NODE2_ID) {
					atomic_store(&s_node_game[node_id],
						     recorded.data[0]);
				}
			}
			(void)hq_can_send(can, &response, 0u);
		}
	} else if (frame->id == 0x600u + node_id && frame->len == 8u &&
		   (frame->data[0] & 0xe0u) == 0x60u && s_fake_sdo_size > 4u) {
		uint8_t data[8] = { 0 };
		size_t size = fake_sdo_value(s_fake_sdo_index, s_fake_sdo_subindex,
					     data, identity);

		if (size == s_fake_sdo_size) {
			hal_can_frame_t response = { 0 };
			uint8_t toggle = frame->data[0] & 0x10u;
			size_t offset = toggle != 0u ? 7u : 0u;
			size_t chunk = size - offset > 7u ? 7u : size - offset;

			response.id = 0x580u + node_id;
			response.len = 8u;
			response.data[0] = toggle |
					   (offset + chunk == size ? 0x01u : 0u) |
					   (uint8_t)((7u - chunk) << 1);
			memcpy(&response.data[1], &data[offset], chunk);
			(void)hq_can_send(can, &response, 0u);
		}
	}
}

/* Answers for whichever spread node a request addresses. */
static void fake_spread_on_frame(hq_can_t *can, const hal_can_frame_t *frame,
				 void *user)
{
	unsigned int node_id = 0u;

	(void)user;
	if (frame->id > 0x600u && frame->id <= 0x67fu) {
		node_id = frame->id - 0x600u;
	} else if (frame->id == ER_ID_NMT && frame->len == 2u) {
		node_id = frame->data[1];
	}
	if (node_id != 0u) {
		s_spread_node_id = node_id;
		fake_node_on_frame(can, frame, (void *)(uintptr_t)node_id);
		s_spread_node_id = 0u;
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

void setUp(void)
{
	hal_can_filter_t filter = { .id = 0u, .mask = 0u, .extended = false };
	er_gateway_config_t config = { 0 };
	size_t index;

	integration_stub_reset();
	memset(&s_entity, 0, sizeof(s_entity));
	memset(s_entity_storage, 0, sizeof(s_entity_storage));
	TEST_ASSERT_EQUAL_INT(
		HQ_ENTITY_OK,
		hq_entity_init(&s_entity, &hq_contract_er_gateway_entity_table,
			       s_entity_storage,
			       sizeof(s_entity_storage) / sizeof(s_entity_storage[0])));
	atomic_init(&s_now_ms, 1000u);
	atomic_init(&s_nmt_starts, 0u);
	atomic_init(&s_block_identity_sdo, false);
	atomic_init(&s_early_tpdos, false);
	atomic_init(&s_block_event_sdo, false);
	atomic_init(&s_block_initial_sdo, false);
	atomic_init(&s_initial_uid_empty, false);
	atomic_init(&s_initial_on, 0u);
	atomic_init(&s_initial_level, 0u);
	s_fifo_count = 0u;
	s_fifo_seq = 0u;
	s_fifo_boot = FAKE_BOOT_ID;
	s_fifo_lost = 0u;
	atomic_init(&s_fifo_acks, 0u);
	atomic_init(&s_block_ack, false);
	for (index = 0u; index < ARRAY_SIZE(s_event_sdo_reads); index++) {
		atomic_init(&s_event_sdo_reads[index], 0u);
	}
	for (index = 0u; index < ARRAY_SIZE(s_state_sdo_reads); index++) {
		atomic_init(&s_state_sdo_reads[index], 0u);
	}
	s_fake_sdo_index = 0u;
	s_fake_sdo_subindex = 0u;
	s_fake_sdo_size = 0u;
	memset(s_command_writes, 0, sizeof(s_command_writes));
	atomic_init(&s_command_write_count, 0u);
	atomic_init(&s_command_abort_code, 0u);
	atomic_init(&s_block_command_sdo, false);
	for (index = 0u; index < ARRAY_SIZE(s_node_game); index++) {
		atomic_init(&s_node_game[index], 0u);
	}
	memset(s_identity, 0, sizeof(s_identity));
	s_identity[1] = 0x11111111u;
	s_identity[2] = PRODUCT_CODE;
	s_identity[3] = REVISION;
	s_identity[4] = SERIAL;
	memset(s_identity2, 0, sizeof(s_identity2));
	s_identity2[1] = 0x22222222u;
	s_identity2[2] = PRODUCT_CODE;
	s_identity2[3] = REVISION;
	s_identity2[4] = SERIAL2;
	start_can(&s_node_can, 0);
	start_can(&s_gateway_can, 1);
	TEST_ASSERT_EQUAL_INT(
		HQ_CAN_OK,
		hq_can_subscribe(&s_node_can, &filter, fake_node_on_frame,
				 (void *)(uintptr_t)NODE_ID, &s_fake_consumer));
	TEST_ASSERT_EQUAL_INT(
		HQ_CAN_OK,
		hq_can_subscribe(&s_node_can, &filter, fake_node_on_frame,
				 (void *)(uintptr_t)NODE2_ID, &s_fake2_consumer));
	config.can = &s_gateway_can;
	config.node_device_prefix = "node";
	config.devices = s_devices;
	config.device_count = ARRAY_SIZE(s_devices);
	config.entity_device = &s_entity;
	config.fw_version = "1.2.3";
	config.heartbeat_period_ms = 1000u;
	config.gm_timeout_ms = 40u;
	config.sdo_timeout_ms = 20u;
	config.node_timeout_ms = 1000u;
	config.now_ms = fake_now;
	TEST_ASSERT_TRUE(er_gateway_init(&s_gateway, &config));
}

void tearDown(void)
{
	er_gateway_deinit(&s_gateway);
	(void)hq_can_unsubscribe(&s_node_can, s_fake_consumer);
	(void)hq_can_unsubscribe(&s_node_can, s_fake2_consumer);
	(void)hq_can_deinit(&s_node_can);
	(void)hq_can_deinit(&s_gateway_can);
	memset(&s_entity, 0, sizeof(s_entity));
}

static void send_frame(uint32_t id, const uint8_t *data, uint8_t length)
{
	hal_can_frame_t frame = { 0 };

	frame.id = id;
	frame.len = length;
	memcpy(frame.data, data, length);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_node_can, &frame, 20u));
}

static void send_node_heartbeat(unsigned int node_id, uint8_t state)
{
	send_frame(0x700u + node_id, &state, 1u);
}

static void send_heartbeat(uint8_t state)
{
	send_node_heartbeat(NODE_ID, state);
}

static void send_state(void)
{
	static const uint8_t payload[] = { 1u, 0x2cu, 0x01u, 0u, 0u };

	send_frame(0x180u + NODE_ID, payload, sizeof(payload));
}

/* The TPDO of the FIFO: newest seq and lost events. */
static void send_fifo_tpdo(void)
{
	uint8_t payload[6];

	pthread_mutex_lock(&s_fifo_lock);
	put_le(&payload[0], 4u, s_fifo_seq);
	put_le(&payload[4], 2u, s_fifo_lost);
	pthread_mutex_unlock(&s_fifo_lock);
	send_frame(FIFO_TPDO_BASE + NODE_ID, payload, sizeof(payload));
}

/* Queue an event on the fake node, without announcing it. */
static void queue_event(uint8_t entity, uint8_t code, const void *data,
			uint8_t length)
{
	fake_event_t *event;

	pthread_mutex_lock(&s_fifo_lock);
	TEST_ASSERT_TRUE(s_fifo_count < FAKE_FIFO_MAX);
	event = &s_fifo[s_fifo_count++];
	memset(event, 0, sizeof(*event));
	event->seq = ++s_fifo_seq;
	event->entity = entity;
	event->code = code;
	event->length = length;
	if (length > 0u) {
		memcpy(event->data, data, length);
	}
	pthread_mutex_unlock(&s_fifo_lock);
}

/* An event of the "reader" entity of the hand-made table. */
static void send_event(uint8_t code, const char *text)
{
	queue_event(1u, code, text, text != NULL ? UID_TEXT_SIZE : 0u);
	send_fifo_tpdo();
}

static void pump(unsigned int duration_ms)
{
	unsigned int elapsed;

	for (elapsed = 0u; elapsed < duration_ms; elapsed += 5u) {
		atomic_fetch_add(&s_now_ms, 5u);
		er_gateway_step(&s_gateway);
		osal_task_delay_ms(2u);
	}
}

static bool wait_for(bool (*done)(void), unsigned int timeout_ms)
{
	unsigned int elapsed;

	for (elapsed = 0u; elapsed < timeout_ms; elapsed += 5u) {
		if (done()) {
			return true;
		}
		pump(5u);
	}
	return done();
}

static bool child_present(void)
{
	return integration_stub_find_child(CHILD_ID) != NULL;
}

static bool child2_present(void)
{
	return integration_stub_find_child(CHILD2_ID) != NULL;
}

static bool child_online(void)
{
	hq_integration_stub_child_t *child = integration_stub_find_child(CHILD_ID);

	return child != NULL && child->online;
}

static bool child_timed_out(void)
{
	hq_integration_stub_child_t *child = integration_stub_find_child(CHILD_ID);

	return child != NULL && !child->online && child->online_updates >= 2u;
}

static bool one_state(void)
{
	return hq_integration_stub.child_state_count == 1u;
}

static bool two_states(void)
{
	return hq_integration_stub.child_state_count == 2u;
}

static bool child_ready(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE_ID);

	return node != NULL && atomic_load(&node->child_ready);
}

/* The second board's identity, found under the first node id. */
static bool child2_ready_on_node1(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE_ID);

	return node != NULL && atomic_load(&node->child_ready) &&
	       strcmp(node->device_id, CHILD2_ID) == 0;
}

static bool child2_ready(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE2_ID);

	return node != NULL && atomic_load(&node->child_ready);
}

static bool one_command_write(void)
{
	return atomic_load(&s_command_write_count) >= 1u;
}

static bool two_command_writes(void)
{
	return atomic_load(&s_command_write_count) >= 2u;
}

static bool three_command_writes(void)
{
	return atomic_load(&s_command_write_count) >= 3u;
}

static bool four_command_writes(void)
{
	return atomic_load(&s_command_write_count) >= 4u;
}

static bool one_event(void)
{
	return hq_integration_stub.child_event_count == 1u;
}

static bool two_events(void)
{
	return hq_integration_stub.child_event_count == 2u;
}

static bool one_result(void)
{
	return hq_integration_stub.result_count == 1u;
}

/* The gateway has read the FIFO to its end. */
static bool fifo_idle(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE_ID);

	return node != NULL && !node->child_fifo.pending &&
	       node->child_fifo.step == ER_GATEWAY_FIFO_IDLE;
}

static void identify_node(void)
{
	send_heartbeat(ER_NMT_BOOTUP);
	/*
	 * On a loaded host an SDO answer can miss the short timeout; the wait
	 * covers the retry of the identification.
	 */
	TEST_ASSERT_TRUE(wait_for(child_present, 3000u));
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_ready, 3000u));
}

static void identify_command_node(void)
{
	identify_node();
	TEST_ASSERT_TRUE(wait_for(fifo_idle, 1000u));
}

static void identify_second_unsupported_node(void)
{
	s_identity2[2] = 0xdeadbeefu;
	send_node_heartbeat(NODE2_ID, ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(child2_present, 500u));
	send_node_heartbeat(NODE2_ID, ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child2_ready, 1000u));
	TEST_ASSERT_TRUE(integration_stub_find_child(CHILD2_ID)->unsupported);
}

static void test_identification_discovery_heartbeat_state_and_timeout(void)
{
	hq_integration_stub_child_t *child;

	identify_node();
	child = integration_stub_find_child(CHILD_ID);
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, child->id);
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, child->name);
	TEST_ASSERT_EQUAL_STRING("er_test_node", child->device_type);
	TEST_ASSERT_EQUAL_STRING("00000102", child->contract_rev);
	TEST_ASSERT_EQUAL_STRING("1.2.3", child->fw_version);
	TEST_ASSERT_EQUAL_STRING(s_devices[0].meta_entities_json,
				 child->meta_entities_json);
	TEST_ASSERT_FALSE(child->unsupported);
	TEST_ASSERT_FALSE(child->revision_mismatch);
	TEST_ASSERT_GREATER_OR_EQUAL_UINT(1u, atomic_load(&s_nmt_starts));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_STRING("{\"out1\":{\"on\":false,\"level\":0}}",
				 hq_integration_stub.child_states[0]);
	TEST_ASSERT_GREATER_OR_EQUAL_UINT(1u, atomic_load(&s_state_sdo_reads[1]));
	TEST_ASSERT_GREATER_OR_EQUAL_UINT(1u, atomic_load(&s_state_sdo_reads[2]));

	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));
	hq_integration_stub.child_state_failures_left = 100;
	send_state();
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	hq_integration_stub.child_state_failures_left = 0;
	TEST_ASSERT_TRUE(wait_for(two_states, 100u));
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, hq_integration_stub.child_state_ids[1]);
	TEST_ASSERT_EQUAL_STRING("{\"out1\":{\"on\":true,\"level\":300}}",
				 hq_integration_stub.child_states[1]);
	send_state();
	pump(20u);
	TEST_ASSERT_EQUAL_UINT(2u, hq_integration_stub.child_state_count);

	TEST_ASSERT_TRUE(child_online());
	s_gateway.config.node_timeout_ms = 40u;
	atomic_fetch_add(&s_now_ms, 100u);
	TEST_ASSERT_TRUE(wait_for(child_timed_out, 100u));
}

static void test_unknown_product_is_an_unsupported_empty_child(void)
{
	hq_integration_stub_child_t *child;

	s_identity[2] = 0xdeadbeefu;
	identify_node();
	child = integration_stub_find_child(CHILD_ID);
	TEST_ASSERT_TRUE(child->unsupported);
	TEST_ASSERT_FALSE(child->revision_mismatch);
	TEST_ASSERT_EQUAL_UINT(0u, child->entity_count);
	TEST_ASSERT_EQUAL_STRING("[]", child->meta_entities_json);
	TEST_ASSERT_EQUAL_STRING("", child->device_type);
	TEST_ASSERT_EQUAL_STRING("00000102", child->contract_rev);

	send_state();
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_state_count);
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));
}

static void test_other_revision_is_a_child_that_is_not_decoded(void)
{
	static const char *const commands[][2] = {
		{ "out1.set", "{\"on\":true}" },
		{ "configure",
		  "{\"entity\":\"out1\",\"id\":\"invert\",\"value\":\"true\"}" },
		{ "reset", "{}" },
	};
	hq_integration_stub_child_t *child;
	size_t index;

	s_identity[3] = REVISION + 1u;
	identify_node();
	child = integration_stub_find_child(CHILD_ID);
	TEST_ASSERT_TRUE(child->revision_mismatch);
	TEST_ASSERT_FALSE(child->unsupported);
	TEST_ASSERT_EQUAL_STRING("er_test_node", child->device_type);
	TEST_ASSERT_EQUAL_STRING("00000103", child->contract_rev);
	TEST_ASSERT_EQUAL_STRING(s_devices[0].meta_entities_json,
				 child->meta_entities_json);

	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));
	send_state();
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);
	TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&s_state_sdo_reads[1]));

	for (index = 0u; index < ARRAY_SIZE(commands); index++) {
		TEST_ASSERT_EQUAL_INT(
			HQ_INTEGRATION_COMMAND_REJECTED,
			integration_stub_deliver_child_command(
				CHILD_ID, commands[index][0], commands[index][1]));
		TEST_ASSERT_EQUAL_STRING("{\"code\":\"revision_mismatch\"}",
					 hq_integration_stub.callback_response);
	}
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&s_command_write_count));
	TEST_ASSERT_NOT_NULL(er_gateway_find_node(&s_gateway, NODE_ID));

	/* New firmware with the expected revision is decoded again. */
	s_identity[3] = REVISION;
	send_heartbeat(ER_NMT_BOOTUP);
	pump(10u);
	TEST_ASSERT_TRUE(wait_for(child_present, 500u));
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_ready, 1000u));
	TEST_ASSERT_FALSE(integration_stub_find_child(CHILD_ID)->revision_mismatch);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
}

static void test_truncated_state_frame_is_ignored(void)
{
	identify_node();
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	send_frame(0x180u + NODE_ID, (const uint8_t[]){ 1u, 0x2cu }, 2u);
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	send_state();
	TEST_ASSERT_TRUE(wait_for(two_states, 100u));
	TEST_ASSERT_EQUAL_STRING("{\"out1\":{\"on\":true,\"level\":300}}",
				 hq_integration_stub.child_states[1]);
}

static void test_lost_events_are_reported_in_the_child_state(void)
{
	static const uint8_t fifo[] = { 9u, 0u, 0u, 0u, 3u, 0u };

	identify_command_node();
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	pthread_mutex_lock(&s_fifo_lock);
	s_fifo_lost = 3u;
	pthread_mutex_unlock(&s_fifo_lock);
	send_frame(FIFO_TPDO_BASE + NODE_ID, fifo, sizeof(fifo));
	TEST_ASSERT_TRUE(wait_for(two_states, 100u));
	TEST_ASSERT_EQUAL_STRING(
		"{\"out1\":{\"on\":false,\"level\":0},\"events_lost\":{\"count\":3}}",
		hq_integration_stub.child_states[1]);
}

static void test_sdo_response_frame_is_not_decoded_as_state(void)
{
	identify_node();
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	send_frame(0x580u + NODE_ID,
		   (const uint8_t[]){ 0x43u, 0x18u, 0x10u, 1u, 0u, 0u, 0u, 0u },
		   8u);
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
}

static bool eight_events(void)
{
	return hq_integration_stub.child_event_count == 8u && fifo_idle();
}

static bool three_events(void)
{
	return hq_integration_stub.child_event_count == 3u;
}

static bool one_ack(void)
{
	return atomic_load(&s_fifo_acks) == 1u;
}

static bool fifo_read(void)
{
	return fake_fifo_count() == 0u && fifo_idle();
}

static void test_event_fifo_change_publishes_child_events(void)
{
	identify_command_node();
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);

	hq_integration_stub.child_event_failures_left = 100;
	send_event(1u, "ABC123");
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);
	/* Not published, so not acknowledged. */
	TEST_ASSERT_EQUAL_UINT(1u, fake_fifo_count());
	hq_integration_stub.child_event_failures_left = 0;
	TEST_ASSERT_TRUE(wait_for(fifo_read, 1000u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_event_count);
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, hq_integration_stub.child_event_ids[0]);
	TEST_ASSERT_EQUAL_STRING("reader", hq_integration_stub.child_event_entities[0]);
	TEST_ASSERT_EQUAL_STRING("tag_detected", hq_integration_stub.child_event_names[0]);
	TEST_ASSERT_EQUAL_STRING("{\"uid\":\"ABC123\"" EVENT_ID("1"),
				 hq_integration_stub.child_event_data[0]);

	/* A repeated TPDO with the same newest seq reads nothing. */
	atomic_store(&s_event_sdo_reads[1], 0u);
	send_fifo_tpdo();
	pump(60u);
	TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&s_event_sdo_reads[1]));

	send_event(2u, NULL);
	TEST_ASSERT_TRUE(wait_for(two_events, 1000u));
	TEST_ASSERT_EQUAL_STRING("tag_removed", hq_integration_stub.child_event_names[1]);
	/* An event without fields carries its identity alone. */
	TEST_ASSERT_EQUAL_STRING("{\"event_id\":\"" CHILD_ID "-0000b001-2\"}",
				 hq_integration_stub.child_event_data[1]);
}

static void test_burst_of_events_is_published_in_order(void)
{
	static const char *const uids[] = { "UID001", "UID002", "UID003",
					    "UID004", "UID005", "UID006",
					    "UID007", "UID008" };
	char expected[96];
	size_t index;

	identify_command_node();
	for (index = 0u; index < ARRAY_SIZE(uids); index++) {
		queue_event(1u, 1u, uids[index], UID_TEXT_SIZE);
	}
	send_fifo_tpdo();
	TEST_ASSERT_TRUE(wait_for(eight_events, 3000u));
	for (index = 0u; index < ARRAY_SIZE(uids); index++) {
		(void)snprintf(expected, sizeof(expected),
			       "{\"uid\":\"%s\",\"event_id\":\"" CHILD_ID
			       "-0000b001-%u\"}",
			       uids[index], (unsigned int)(index + 1u));
		TEST_ASSERT_EQUAL_STRING(expected,
					 hq_integration_stub.child_event_data[index]);
	}
	TEST_ASSERT_EQUAL_UINT(8u, atomic_load(&s_fifo_acks));
	TEST_ASSERT_EQUAL_UINT(0u, fake_fifo_count());
}

/* Events queued before the gateway knew the node were never published. */
static void test_events_queued_before_identification_are_published(void)
{
	queue_event(1u, 1u, "EARLY1", UID_TEXT_SIZE);
	identify_node();
	TEST_ASSERT_TRUE(wait_for(one_event, 1000u));
	TEST_ASSERT_EQUAL_STRING("{\"uid\":\"EARLY1\"" EVENT_ID("1"),
				 hq_integration_stub.child_event_data[0]);
}

static void test_lost_acknowledge_does_not_publish_twice(void)
{
	identify_command_node();
	atomic_store(&s_block_ack, true);
	send_event(1u, "ABC123");
	TEST_ASSERT_TRUE(wait_for(one_event, 1000u));
	pump(400u);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_event_count);
	TEST_ASSERT_EQUAL_UINT(1u, fake_fifo_count());
	atomic_store(&s_block_ack, false);
	TEST_ASSERT_TRUE(wait_for(fifo_read, 2000u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_event_count);
}

static void test_command_is_served_between_the_records_of_a_burst(void)
{
	unsigned int index;

	identify_command_node();
	for (index = 0u; index < 8u; index++) {
		queue_event(1u, 1u, "BURST1", UID_TEXT_SIZE);
	}
	send_fifo_tpdo();
	TEST_ASSERT_TRUE(wait_for(one_ack, 1000u));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.set",
						       "{\"on\":true}"));
	TEST_ASSERT_TRUE(wait_for(one_result, 2000u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_TRUE(hq_integration_stub.child_event_count < 8u);
	TEST_ASSERT_TRUE(wait_for(eight_events, 3000u));
}

static void test_node_reboot_in_the_middle_of_a_burst(void)
{
	identify_command_node();
	queue_event(1u, 1u, "BOOT01", UID_TEXT_SIZE);
	queue_event(1u, 1u, "BOOT02", UID_TEXT_SIZE);
	queue_event(1u, 1u, "BOOT03", UID_TEXT_SIZE);
	/* The first record is published, its acknowledge never arrives. */
	atomic_store(&s_block_ack, true);
	send_fifo_tpdo();
	TEST_ASSERT_TRUE(wait_for(one_event, 1000u));

	/* The node restarts: empty FIFO, new boot id, seq from 1 again. */
	pthread_mutex_lock(&s_fifo_lock);
	s_fifo_count = 0u;
	s_fifo_seq = 0u;
	s_fifo_boot = 0x0000b002u;
	pthread_mutex_unlock(&s_fifo_lock);
	atomic_store(&s_block_ack, false);
	send_heartbeat(ER_NMT_BOOTUP);
	queue_event(1u, 1u, "NEW001", UID_TEXT_SIZE);
	pump(20u);
	TEST_ASSERT_TRUE(wait_for(child_present, 500u));
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(two_events, 2000u));
	/* Same seq as the event of the previous boot, published all the same. */
	TEST_ASSERT_EQUAL_STRING("{\"uid\":\"NEW001\",\"event_id\":\"" CHILD_ID
				 "-0000b002-1\"}",
				 hq_integration_stub.child_event_data[1]);
	send_event(1u, "NEW002");
	TEST_ASSERT_TRUE(wait_for(three_events, 1000u));
	TEST_ASSERT_EQUAL_STRING("{\"uid\":\"NEW002\",\"event_id\":\"" CHILD_ID
				 "-0000b002-2\"}",
				 hq_integration_stub.child_event_data[2]);
}

static void test_overflow_of_the_node_is_in_the_child_state(void)
{
	s_fifo_lost = 2u;
	identify_command_node();
	/* Read by SDO: no TPDO of the FIFO was sent. */
	TEST_ASSERT_TRUE(wait_for(two_states, 500u));
	TEST_ASSERT_EQUAL_STRING(
		"{\"out1\":{\"on\":false,\"level\":0},"
		"\"events_lost\":{\"count\":2}}",
		hq_integration_stub.child_states[1]);
}

static void test_operational_entry_tpdo_is_not_needed_for_initial_state(void)
{
	atomic_store(&s_early_tpdos, true);
	atomic_store(&s_initial_on, 1u);
	atomic_store(&s_initial_level, 300u);
	identify_node();

	TEST_ASSERT_GREATER_OR_EQUAL_UINT(1u, atomic_load(&s_nmt_starts));
	TEST_ASSERT_GREATER_OR_EQUAL_UINT(1u, atomic_load(&s_state_sdo_reads[1]));
	TEST_ASSERT_GREATER_OR_EQUAL_UINT(1u, atomic_load(&s_state_sdo_reads[2]));
	TEST_ASSERT_TRUE(wait_for(one_state, 100u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_STRING("{\"out1\":{\"on\":true,\"level\":300}}",
				 hq_integration_stub.child_states[0]);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);

	TEST_ASSERT_TRUE(wait_for(fifo_idle, 1000u));
	send_event(1u, "ABC123");
	TEST_ASSERT_TRUE(wait_for(one_event, 1000u));
	TEST_ASSERT_EQUAL_STRING("{\"uid\":\"ABC123\"" EVENT_ID("1"),
				 hq_integration_stub.child_event_data[0]);
	pump(30u);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
}

static void test_state_frame_is_accepted_while_the_fifo_is_read(void)
{
	atomic_store(&s_block_event_sdo, true);
	identify_node();

	send_state();
	TEST_ASSERT_TRUE(wait_for(two_states, 100u));
	TEST_ASSERT_EQUAL_STRING("{\"out1\":{\"on\":true,\"level\":300}}",
				 hq_integration_stub.child_states[1]);
	TEST_ASSERT_FALSE(fifo_idle());

	atomic_store(&s_block_event_sdo, false);
	TEST_ASSERT_TRUE(wait_for(fifo_idle, 2000u));
	send_event(1u, "ABC123");
	TEST_ASSERT_TRUE(wait_for(one_event, 1000u));
}

static void test_generated_empty_uid_is_published_as_empty_text(void)
{
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[1];

	s_gateway.config.devices = hq_can_gateway_table;
	s_gateway.config.device_count = HQ_CAN_GATEWAY_TABLE_COUNT;
	s_identity[2] = device->product_code;
	s_identity[3] = device->revision;
	atomic_store(&s_initial_uid_empty, true);
	identify_node();

	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_STRING("{\"rfid\":{\"present\":true,\"uid\":\"\"}}",
				 hq_integration_stub.child_states[0]);
}

static void test_generated_table_reads_the_event_fifo(void)
{
	static const uint8_t uid[8] = { 3u, 0x04u, 0xa1u, 0xb2u };
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[1];

	TEST_ASSERT_EQUAL_STRING("er_rfid_node", device->device_type);
	TEST_ASSERT_EQUAL_UINT(2u, device->tpdo_count);
	TEST_ASSERT_EQUAL_STRING("rfid", device->tpdos[0]->fields[0].entity);
	TEST_ASSERT_EQUAL_UINT(0x2100u, device->tpdos[0]->fields[0].sdo_index);
	TEST_ASSERT_EQUAL_UINT(1u, device->tpdos[0]->fields[0].sdo_subindex);
	TEST_ASSERT_EQUAL_UINT(2u, device->tpdos[1]->fields[0].sdo_subindex);
	TEST_ASSERT_EQUAL_UINT(0u, device->events[0]->entity_index);
	TEST_ASSERT_EQUAL_UINT(0x380u, device->event_fifo_cob_id_base);
	s_gateway.config.devices = hq_can_gateway_table;
	s_gateway.config.device_count = HQ_CAN_GATEWAY_TABLE_COUNT;
	s_gateway.config.node_timeout_ms = 1000u;
	s_identity[2] = device->product_code;
	s_identity[3] = device->revision;
	identify_command_node();
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_STRING("{\"rfid\":{\"present\":true,\"uid\":\"04a1b2c3\"}}",
				 hq_integration_stub.child_states[0]);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);

	queue_event(0u, 1u, uid, sizeof(uid));
	queue_event(0u, 2u, NULL, 0u);
	/* The COB-ID of this table's FIFO TPDO. */
	send_frame(0x380u + NODE_ID, (const uint8_t[]){ 2u, 0u, 0u, 0u, 0u, 0u },
		   6u);
	TEST_ASSERT_TRUE(wait_for(two_events, 2000u));
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, hq_integration_stub.child_event_ids[0]);
	TEST_ASSERT_EQUAL_STRING("rfid", hq_integration_stub.child_event_entities[0]);
	TEST_ASSERT_EQUAL_STRING("tag_detected",
				 hq_integration_stub.child_event_names[0]);
	TEST_ASSERT_EQUAL_STRING("{\"uid\":\"04a1b2\"" EVENT_ID("1"),
				 hq_integration_stub.child_event_data[0]);
	TEST_ASSERT_EQUAL_STRING("tag_removed", hq_integration_stub.child_event_names[1]);
}

static void test_controller_heartbeat_controls_can_forwarding(void)
{
	uint32_t last;

	s_gateway.config.gm_timeout_ms = 40u;
	s_gateway.config.heartbeat_period_ms = 5u;
	pump(5u);
	TEST_ASSERT_FALSE(s_gateway.heartbeat_sent);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.heartbeat_registrations);

	integration_stub_deliver_heartbeat(1u);
	pump(5u);
	TEST_ASSERT_TRUE(s_gateway.heartbeat_sent);
	last = s_gateway.last_heartbeat_ms;

	atomic_fetch_add(&s_now_ms, 40u);
	pump(10u);
	TEST_ASSERT_EQUAL_UINT32(last, s_gateway.last_heartbeat_ms);

	integration_stub_deliver_heartbeat(2u);
	pump(5u);
	TEST_ASSERT_NOT_EQUAL_UINT32(last, s_gateway.last_heartbeat_ms);
}

static void test_game_command_updates_entity_and_every_node(void)
{
	hq_entity_command_result_t result;
	hq_entity_value_t active = {
		.id = "active", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true,
	};
	bool seen[3] = { false, false, false };
	unsigned int index;

	identify_command_node();
	identify_second_unsupported_node();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_entity, "game", &active, 1u, &result));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&s_entity));
	TEST_ASSERT_TRUE(wait_for(two_command_writes, 1000u));
	TEST_ASSERT_EQUAL_UINT(2u, atomic_load(&s_command_write_count));
	for (index = 0u; index < 2u; index++) {
		TEST_ASSERT_EQUAL_UINT(0x2001u, s_command_writes[index].index);
		TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[index].subindex);
		TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[index].size);
		TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[index].data[0]);
		TEST_ASSERT_GREATER_OR_EQUAL_UINT(NODE_ID, s_command_writes[index].node_id);
		TEST_ASSERT_LESS_OR_EQUAL_UINT(NODE2_ID, s_command_writes[index].node_id);
		seen[s_command_writes[index].node_id] = true;
	}
	TEST_ASSERT_TRUE(seen[NODE_ID]);
	TEST_ASSERT_TRUE(seen[NODE2_ID]);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);

	active.as.boolean = false;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_entity, "game", &active, 1u, &result));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&s_entity));
	TEST_ASSERT_TRUE(wait_for(four_command_writes, 1000u));
	TEST_ASSERT_EQUAL_UINT(4u, atomic_load(&s_command_write_count));
	memset(seen, 0, sizeof(seen));
	for (index = 2u; index < 4u; index++) {
		TEST_ASSERT_EQUAL_UINT(0x2001u, s_command_writes[index].index);
		TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[index].subindex);
		TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[index].size);
		TEST_ASSERT_EQUAL_UINT(0u, s_command_writes[index].data[0]);
		TEST_ASSERT_GREATER_OR_EQUAL_UINT(NODE_ID, s_command_writes[index].node_id);
		TEST_ASSERT_LESS_OR_EQUAL_UINT(NODE2_ID, s_command_writes[index].node_id);
		seen[s_command_writes[index].node_id] = true;
	}
	TEST_ASSERT_TRUE(seen[NODE_ID]);
	TEST_ASSERT_TRUE(seen[NODE2_ID]);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
}

static void test_game_command_replays_to_late_and_reconnected_nodes(void)
{
	hq_entity_command_result_t result;
	hq_entity_value_t active = {
		.id = "active", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_entity, "game", &active, 1u, &result));
	TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&s_command_write_count));
	identify_command_node();
	TEST_ASSERT_TRUE(wait_for(one_command_write, 1000u));
	identify_second_unsupported_node();
	TEST_ASSERT_TRUE(wait_for(two_command_writes, 1000u));

	send_node_heartbeat(NODE2_ID, ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(three_command_writes, 1000u));
	TEST_ASSERT_EQUAL_UINT(3u, atomic_load(&s_command_write_count));
	TEST_ASSERT_EQUAL_UINT(NODE2_ID, s_command_writes[2].node_id);
	TEST_ASSERT_EQUAL_UINT(0x2001u, s_command_writes[2].index);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[2].subindex);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[2].data[0]);
}

static void dispatch_game(bool on)
{
	hq_entity_command_result_t result;
	hq_entity_value_t active = {
		.id = "active", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = on,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_entity, "game", &active, 1u,
						 &result));
}

static bool node_game_on(void)
{
	return atomic_load(&s_node_game[NODE_ID]) == 1u;
}

static bool node_game_off(void)
{
	return atomic_load(&s_node_game[NODE_ID]) == 0u;
}

static bool game_synced(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE_ID);

	return node != NULL && !atomic_load(&node->game_command_pending);
}

/* The last state document published for the first node. */
static bool state_reports_pending_game(void)
{
	size_t count = hq_integration_stub.child_state_count;

	return count > 0u &&
	       strstr(hq_integration_stub.child_states[count - 1u],
		      "\"game_sync\":{\"pending\":true}") != NULL;
}

static bool state_reports_synced_game(void)
{
	return !state_reports_pending_game();
}

/* The write times out: it is repeated until the node acknowledges it. */
static void test_game_on_is_retried_after_an_sdo_timeout(void)
{
	identify_command_node();
	atomic_store(&s_block_command_sdo, true);
	dispatch_game(true);
	TEST_ASSERT_TRUE(wait_for(one_command_write, 1000u));
	TEST_ASSERT_TRUE(wait_for(state_reports_pending_game, 1000u));
	TEST_ASSERT_TRUE(node_game_off());
	atomic_store(&s_block_command_sdo, false);
	TEST_ASSERT_TRUE(wait_for(node_game_on, 7000u));
	TEST_ASSERT_TRUE(wait_for(game_synced, 1000u));
	TEST_ASSERT_TRUE(wait_for(state_reports_synced_game, 1000u));
}

static void test_game_off_is_retried_after_an_sdo_abort(void)
{
	unsigned int writes;

	identify_command_node();
	dispatch_game(true);
	TEST_ASSERT_TRUE(wait_for(node_game_on, 1000u));
	atomic_store(&s_command_abort_code, (uint32_t)CO_SDO_AB_GENERAL);
	dispatch_game(false);
	TEST_ASSERT_TRUE(wait_for(two_command_writes, 1000u));
	pump(50u);
	TEST_ASSERT_TRUE(node_game_on());
	atomic_store(&s_command_abort_code, 0u);
	TEST_ASSERT_TRUE(wait_for(node_game_off, 7000u));
	TEST_ASSERT_TRUE(wait_for(game_synced, 1000u));
	writes = atomic_load(&s_command_write_count);
	pump(600u);
	TEST_ASSERT_EQUAL_UINT(writes, atomic_load(&s_command_write_count));
}

/* Refused as not operational: the heartbeat of the node starts the retry. */
static void test_game_refused_as_not_operational_waits_for_the_node(void)
{
	identify_command_node();
	atomic_store(&s_command_abort_code,
		     (uint32_t)CO_SDO_AB_DATA_LOC_CTRL);
	dispatch_game(true);
	TEST_ASSERT_TRUE(wait_for(one_command_write, 1000u));
	pump(600u);
	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));
	atomic_store(&s_command_abort_code, 0u);
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(node_game_on, 1000u));
}

static void test_node_back_from_silence_gets_the_game_state(void)
{
	identify_command_node();
	dispatch_game(true);
	TEST_ASSERT_TRUE(wait_for(node_game_on, 1000u));
	TEST_ASSERT_TRUE(wait_for(game_synced, 1000u));
	atomic_fetch_add(&s_now_ms, 2000u);
	pump(20u);
	/* It lost the flag, and its boot-up was not heard. */
	atomic_store(&s_node_game[NODE_ID], 0u);
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(node_game_on, 1000u));
}

static void test_events_of_a_silent_node_are_read_when_it_returns(void)
{
	identify_command_node();
	atomic_fetch_add(&s_now_ms, 2000u);
	pump(20u);
	/* Their TPDOs are lost, and the hand-made node repeats none. */
	queue_event(1u, 1u, "LOST01", UID_TEXT_SIZE);
	queue_event(1u, 1u, "LOST02", UID_TEXT_SIZE);
	pump(100u);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(two_events, 2000u));
}

static bool four_results(void)
{
	return hq_integration_stub.result_count == 4u;
}

/* The game write is not a queued command, so a full queue always drains. */
static void test_full_queue_and_a_pending_game_write_both_complete(void)
{
	er_gateway_node_t *node;
	unsigned int index;

	identify_command_node();
	node = er_gateway_find_node(&s_gateway, NODE_ID);
	for (index = 0u; index < CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE; index++) {
		TEST_ASSERT_EQUAL_INT(
			HQ_INTEGRATION_COMMAND_DEFERRED,
			integration_stub_deliver_child_command(CHILD_ID, "out1.set",
							       "{\"on\":true}"));
	}
	dispatch_game(true);
	TEST_ASSERT_TRUE(atomic_load(&node->game_command_pending));
	TEST_ASSERT_TRUE(wait_for(four_results, 3000u));
	TEST_ASSERT_TRUE(wait_for(node_game_on, 1000u));
}

static void test_queued_child_command_does_not_block_initial_sdo(void)
{
	atomic_store(&s_block_initial_sdo, true);
	send_heartbeat(ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(child_present, 500u));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.set",
						       "{\"on\":true,\"level\":300}"));
	pump(10u);
	atomic_store(&s_block_initial_sdo, false);
	TEST_ASSERT_TRUE(wait_for(one_result, 2000u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_TRUE(er_gateway_find_node(&s_gateway, NODE_ID)->child_initial_sdo_done);
}

static void assert_abort_result(const char *code, uint32_t abort_code)
{
	char expected[64];

	(void)snprintf(expected, sizeof(expected),
		       "{\"code\":\"%s\",\"abort\":\"0x%08" PRIx32 "\"}", code,
		       abort_code);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_REJECTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_EQUAL_STRING(expected, hq_integration_stub.result_responses[0]);
}

static void test_child_command_writes_params_then_trigger(void)
{
	static const uint8_t expected_level[] = { 0x2cu, 0x01u, 0u, 0u };

	identify_command_node();
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_command_registrations);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(
			CHILD_ID, "out1.set", "{\"on\":true,\"level\":300}"));
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));

	TEST_ASSERT_EQUAL_UINT(3u, atomic_load(&s_command_write_count));
	TEST_ASSERT_EQUAL_UINT(0x2200u, s_command_writes[0].index);
	TEST_ASSERT_EQUAL_UINT(2u, s_command_writes[0].subindex);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[0].size);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[0].data[0]);
	TEST_ASSERT_EQUAL_UINT(3u, s_command_writes[1].subindex);
	TEST_ASSERT_EQUAL_UINT(4u, s_command_writes[1].size);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_level, s_command_writes[1].data, 4u);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[2].subindex);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[2].size);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[2].data[0]);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"ok\"}",
				 hq_integration_stub.result_responses[0]);
}

static void test_configure_writes_parameter_object(void)
{
	identify_command_node();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(
			CHILD_ID, "configure",
			"{\"entity\":\"out1\",\"id\":\"failsafe\",\"value\":\"hold\"}"));
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));

	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));
	TEST_ASSERT_EQUAL_UINT(0x2301u, s_command_writes[0].index);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[0].subindex);
	TEST_ASSERT_EQUAL_UINT(1u, s_command_writes[0].size);
	TEST_ASSERT_EQUAL_UINT(2u, s_command_writes[0].data[0]);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"ok\"}",
				 hq_integration_stub.result_responses[0]);
}

static void test_child_command_returns_sdo_abort(void)
{
	identify_command_node();
	atomic_store(&s_command_abort_code, (unsigned int)CO_SDO_AB_INVALID_VALUE);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
						       "{\"ms\":25}"));
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));

	assert_abort_result("invalid_param", 0x06090030u);
	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));
	TEST_ASSERT_EQUAL_UINT(2u, s_command_writes[0].subindex);
}

static void test_child_command_returns_sdo_timeout(void)
{
	identify_command_node();
	atomic_store(&s_block_command_sdo, true);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
						       "{\"ms\":25}"));
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));

	assert_abort_result("timeout", 0x05040000u);
	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));
}

static void assert_node_abort_maps_to(uint32_t abort_code, const char *code)
{
	identify_command_node();
	atomic_store(&s_command_abort_code, (unsigned int)abort_code);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
						       "{\"ms\":25}"));
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));
	assert_abort_result(code, abort_code);
}

static void test_child_command_device_state_abort_is_failsafe(void)
{
	assert_node_abort_maps_to(0x08000022u, "failsafe");
}

static void test_child_command_data_transfer_abort_is_invalid_param(void)
{
	assert_node_abort_maps_to(0x08000020u, "invalid_param");
}

static void test_child_command_local_control_abort_is_sdo_abort(void)
{
	/* A node that is not operational: not to be mistaken for fail-safe. */
	assert_node_abort_maps_to(0x08000021u, "sdo_abort");
}

static void test_child_command_other_abort_is_sdo_abort(void)
{
	assert_node_abort_maps_to(0x06010002u, "sdo_abort");
}

static void test_child_command_bad_params_are_invalid_param(void)
{
	identify_command_node();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
						       "{}"));
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"invalid_param\"}",
				 hq_integration_stub.result_responses[0]);
}

static void test_child_command_unknown_name_is_unknown_command(void)
{
	identify_command_node();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_REJECTED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.blink",
						       "{}"));
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"unknown_command\"}",
				 hq_integration_stub.result_responses[0]);
}

static void test_child_command_of_a_rebooted_node_is_sdo_abort(void)
{
	identify_command_node();
	atomic_store(&s_block_command_sdo, true);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
						       "{\"ms\":25}"));
	pump(2u);
	send_heartbeat(ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(one_result, 1000u));
	assert_abort_result("sdo_abort", 0x08000000u);
}

static void test_child_command_queue_overflow_is_busy(void)
{
	unsigned int index;

	identify_command_node();
	atomic_store(&s_block_command_sdo, true);
	for (index = 0u; index < CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE; index++) {
		TEST_ASSERT_EQUAL_INT(
			HQ_INTEGRATION_COMMAND_DEFERRED,
			integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
							       "{\"ms\":25}"));
	}
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	pump(5u);
	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));

	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_REJECTED,
		integration_stub_deliver_child_command(CHILD_ID, "out1.pulse",
						       "{\"ms\":25}"));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_REJECTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_EQUAL_STRING("{\"code\":\"busy\"}",
				 hq_integration_stub.result_responses[0]);
	pump(5u);
	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));
}

typedef struct {
	const char *name;
	const char *payload;
	atomic_bool done;
	hq_integration_command_result_t result;
} delivery_t;

static void *deliver_from_integration_task(void *argument)
{
	delivery_t *delivery = argument;

	delivery->result = integration_stub_deliver_child_command(
		CHILD_ID, delivery->name, delivery->payload);
	atomic_store(&delivery->done, true);
	return NULL;
}

static void test_command_waits_for_the_lock_and_is_queued(void)
{
	delivery_t delivery = { .name = "out1.pulse", .payload = "{\"ms\":25}" };
	pthread_t thread;

	identify_command_node();
	atomic_init(&delivery.done, false);
	/* This task plays the step task in the middle of a locked section. */
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_mutex_take(s_gateway.command_mutex));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL,
						deliver_from_integration_task,
						&delivery));
	osal_task_delay_ms(10u);
	TEST_ASSERT_FALSE(atomic_load(&delivery.done));
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_mutex_give(s_gateway.command_mutex));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(thread, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_DEFERRED, delivery.result);
	pump(20u);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
}

typedef struct {
	atomic_bool done;
	hq_entity_status_t status;
} game_t;

static void *start_game_from_integration_task(void *argument)
{
	game_t *game = argument;
	hq_entity_value_t active = { .id = "active",
				     .type = HQ_ENTITY_VALUE_BOOL,
				     .as.boolean = true };
	hq_entity_command_result_t result = { 0 };

	game->status = hq_entity_dispatch(&s_entity, "game", &active, 1u,
					  &result);
	atomic_store(&game->done, true);
	return NULL;
}

static void test_game_command_waits_for_the_lock(void)
{
	game_t game = { 0 };
	pthread_t thread;

	identify_command_node();
	atomic_init(&game.done, false);
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_mutex_take(s_gateway.command_mutex));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL,
						start_game_from_integration_task,
						&game));
	osal_task_delay_ms(10u);
	TEST_ASSERT_FALSE(atomic_load(&game.done));
	TEST_ASSERT_EQUAL_INT(OSAL_SUCCESS,
			      osal_mutex_give(s_gateway.command_mutex));
	TEST_ASSERT_EQUAL_INT(0, pthread_join(thread, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, game.status);
	pump(20u);
	TEST_ASSERT_EQUAL_UINT(1u, atomic_load(&s_command_write_count));
}

static void test_frame_accepted_before_a_reset_is_dropped(void)
{
	static const uint8_t stale[] = { 1u, 0x2cu, 0x01u, 0u, 0u };
	hal_can_frame_t frame = { .id = 0x180u + NODE_ID,
				  .len = sizeof(stale) };
	er_gateway_node_t *node;
	unsigned int generation;
	unsigned int states;

	memcpy(frame.data, stale, sizeof(stale));
	identify_command_node();
	node = er_gateway_find_node(&s_gateway, NODE_ID);
	TEST_ASSERT_NOT_NULL(node);
	/* The CAN task has accepted the frame but not queued it yet. */
	TEST_ASSERT_TRUE(er_gateway_child_frame_claim(node, &generation));

	/* Another board takes over the node id. */
	s_identity[4] = SERIAL2;
	send_heartbeat(ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(child2_ready_on_node1, 1000u));
	pump(20u);
	states = hq_integration_stub.child_state_count;

	er_gateway_child_frame_push(node, &frame, generation);
	pump(20u);
	TEST_ASSERT_EQUAL_UINT(states, hq_integration_stub.child_state_count);

	/* A frame of the new identity still gets through. */
	TEST_ASSERT_TRUE(er_gateway_child_frame_claim(node, &generation));
	er_gateway_child_frame_push(node, &frame, generation);
	pump(20u);
	TEST_ASSERT_EQUAL_UINT(states + 1u,
			       hq_integration_stub.child_state_count);
}

/* The CAN task reads the node id of a slot while the step task frees and
 * takes it again. A race detector (-fsanitize=thread) sees a plain access. */
static void test_frames_arrive_while_the_slot_changes_its_node(void)
{
	unsigned int round;

	static const uint8_t other[] = { 0u };

	identify_command_node();
	for (round = 0u; round < 20u; round++) {
		/* No TPDO of the node: matched against its id, never queued,
		 * so nothing orders the read before the write below. */
		send_frame(0x123u, other, sizeof(other));
		/* Lets the CAN task look at the slot; no synchronisation. */
		osal_task_delay_ms(2u);
		er_gateway_node_refused(&s_gateway,
					er_gateway_find_node(&s_gateway, NODE_ID));
		send_heartbeat(ER_NMT_BOOTUP);
		TEST_ASSERT_TRUE(wait_for(child_present, 500u));
		pump(20u);
	}
}

static void test_table_holds_max_nodes_spread_over_the_id_range(void)
{
	hal_can_filter_t filter = { .id = 0u, .mask = 0u, .extended = false };
	hq_can_consumer_t consumer;
	char child_id[32];
	size_t index;

	TEST_ASSERT_EQUAL_UINT(CONFIG_HQ_CAN_GATEWAY_MAX_NODES,
			       ARRAY_SIZE(s_spread_ids));
	/* The two default fake nodes would answer for ids used here. */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_node_can,
							    s_fake_consumer));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_node_can,
							    s_fake2_consumer));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_node_can, &filter,
					       fake_spread_on_frame, NULL,
					       &consumer));
	for (index = 0u; index < ARRAY_SIZE(s_spread_ids); index++) {
		send_node_heartbeat(s_spread_ids[index], ER_NMT_BOOTUP);
		pump(100u);
	}
	for (index = 0u; index < ARRAY_SIZE(s_spread_ids); index++) {
		er_gateway_node_t *node =
			er_gateway_find_node(&s_gateway, s_spread_ids[index]);

		(void)snprintf(child_id, sizeof(child_id), "node-%08x",
			       0x1000u + s_spread_ids[index]);
		TEST_ASSERT_NOT_NULL(node);
		TEST_ASSERT_EQUAL_UINT(s_spread_ids[index], node->node_id);
		TEST_ASSERT_TRUE(atomic_load(&node->child_ready));
		TEST_ASSERT_NOT_NULL(integration_stub_find_child(child_id));
	}
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_child_command("node-0000101f", "out1.set",
						       "{\"on\":true,\"level\":1}"));
	TEST_ASSERT_TRUE(wait_for(one_result, 2000u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	TEST_ASSERT_EQUAL_UINT(31u, s_command_writes[0].node_id);

	send_node_heartbeat(2u, ER_NMT_BOOTUP);
	pump(50u);
	TEST_ASSERT_NULL(er_gateway_find_node(&s_gateway, 2u));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_unsubscribe(&s_node_can, consumer));
}

static unsigned int s_ninth_sdo_requests;
static char s_evicted_state[64];

static void count_ninth_requests(hq_can_t *can, const hal_can_frame_t *frame,
				 void *user)
{
	(void)can;
	(void)user;
	if (frame->id == 0x600u + NODE2_ID) {
		s_ninth_sdo_requests++;
	}
}

static void assert_gateway_state(const char *expected)
{
	cJSON *state = cJSON_CreateObject();
	char *printed;

	TEST_ASSERT_NOT_NULL(state);
	TEST_ASSERT_TRUE(er_gateway_add_state(&s_gateway, state));
	printed = cJSON_PrintUnformatted(state);
	TEST_ASSERT_NOT_NULL(printed);
	TEST_ASSERT_EQUAL_STRING(expected, printed);
	cJSON_free(printed);
	cJSON_Delete(state);
}

static void test_ninth_node_is_rejected_until_a_slot_frees_up(void)
{
	hal_can_filter_t filter = { .id = 0u, .mask = 0u, .extended = false };
	hq_can_consumer_t spread;
	hq_can_consumer_t counter;
	hq_entity_command_result_t result;
	hq_entity_value_t active = {
		.id = "active", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true,
	};
	size_t index;

	s_ninth_sdo_requests = 0u;
	s_gateway.config.node_timeout_ms = 100000u;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_node_can,
							    s_fake_consumer));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_node_can,
							    s_fake2_consumer));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_node_can, &filter,
					       fake_spread_on_frame, NULL,
					       &spread));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_node_can, &filter,
					       count_ninth_requests, NULL,
					       &counter));
	for (index = 0u; index < ARRAY_SIZE(s_spread_ids); index++) {
		send_node_heartbeat(s_spread_ids[index], ER_NMT_BOOTUP);
		pump(100u);
	}
	assert_gateway_state("{\"rejected_nodes\":[],\"oversize_state_nodes\":0}");

	send_node_heartbeat(NODE2_ID, ER_NMT_BOOTUP);
	pump(100u);
	TEST_ASSERT_NULL(er_gateway_find_node(&s_gateway, NODE2_ID));
	TEST_ASSERT_EQUAL_UINT(8u, hq_integration_stub.child_count);
	TEST_ASSERT_EQUAL_UINT(0u, s_ninth_sdo_requests);
	assert_gateway_state("{\"rejected_nodes\":[2],\"oversize_state_nodes\":0}");

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&s_entity, "game", &active, 1u,
						 &result));
	pump(300u);
	TEST_ASSERT_EQUAL_UINT(8u, atomic_load(&s_command_write_count));
	TEST_ASSERT_EQUAL_UINT(0u, s_ninth_sdo_requests);

	/* The first node falls silent; the others and the ninth do not. */
	s_gateway.config.node_timeout_ms = 1000u;
	atomic_fetch_add(&s_now_ms, 2000u);
	for (index = 1u; index < ARRAY_SIZE(s_spread_ids); index++) {
		send_node_heartbeat(s_spread_ids[index], ER_NMT_OPERATIONAL);
	}
	send_node_heartbeat(NODE2_ID, ER_NMT_OPERATIONAL);
	(void)osal_task_delay_ms(20u);
	pump(200u);
	TEST_ASSERT_NOT_NULL(er_gateway_find_node(&s_gateway, NODE2_ID));
	TEST_ASSERT_NULL(er_gateway_find_node(&s_gateway, s_spread_ids[0]));
	TEST_ASSERT_EQUAL_UINT(8u, hq_integration_stub.child_count);
	TEST_ASSERT_NOT_NULL(integration_stub_find_child("node-00001002"));
	(void)snprintf(s_evicted_state, sizeof(s_evicted_state),
		       "{\"rejected_nodes\":[%u],\"oversize_state_nodes\":0}",
		       (unsigned)s_spread_ids[0]);
	assert_gateway_state(s_evicted_state);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_unsubscribe(&s_node_can, counter));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_unsubscribe(&s_node_can, spread));
}

static void test_refused_child_frees_its_slot_and_is_retried_later(void)
{
	hq_integration_stub.child_add_failures_left = 100;
	send_heartbeat(ER_NMT_BOOTUP);
	pump(300u);
	TEST_ASSERT_EQUAL_INT(99, hq_integration_stub.child_add_failures_left);
	TEST_ASSERT_NULL(er_gateway_find_node(&s_gateway, NODE_ID));
	assert_gateway_state("{\"rejected_nodes\":[1],\"oversize_state_nodes\":0}");

	hq_integration_stub.child_add_failures_left = 0;
	atomic_fetch_add(&s_now_ms, ER_GATEWAY_REFUSED_RETRY_MS);
	send_heartbeat(ER_NMT_OPERATIONAL);
	(void)osal_task_delay_ms(20u);
	TEST_ASSERT_TRUE(wait_for(child_present, 500u));
	assert_gateway_state("{\"rejected_nodes\":[],\"oversize_state_nodes\":0}");
}

static char s_long_entity[CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX + 1u];

static void test_oversize_child_state_is_counted_once_per_node(void)
{
	static const hq_can_gateway_tpdo_field_t fields[] = {
		{ .entity = s_long_entity, .field = "on",
		  .type = HQ_CAN_GATEWAY_VALUE_BOOL, .size = 1u },
	};
	static const hq_can_gateway_tpdo_t tpdo = {
		.number = 1u, .cob_id_base = 0x180u, .size = 1u,
		.fields = fields, .field_count = 1u,
	};
	static const hq_can_gateway_tpdo_t *const tpdos[] = { &tpdo };
	static const hq_can_gateway_device_t device = {
		.product_code = PRODUCT_CODE, .revision = REVISION,
		.device_type = "er_wide_node",
		.meta_entities_json = "[]", .tpdos = tpdos, .tpdo_count = 1u,
	};
	static const uint8_t on[] = { 1u };

	memset(s_long_entity, 'x', sizeof(s_long_entity) - 1u);
	s_gateway.config.devices = &device;
	s_gateway.config.device_count = 1u;
	identify_node();
	send_frame(0x180u + NODE_ID, on, sizeof(on));
	pump(30u);
	send_frame(0x180u + NODE_ID, on, sizeof(on));
	pump(30u);

	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_state_count);
	assert_gateway_state("{\"rejected_nodes\":[],\"oversize_state_nodes\":1}");
}

static bool both_children_ready(void)
{
	return child_ready() && child2_ready();
}

static bool identification_failed(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE_ID);

	return node != NULL && node->ident_state == ER_GATEWAY_IDENT_FAILED;
}

static void test_gateway_identifies_nodes_that_already_run(void)
{
	send_node_heartbeat(NODE_ID, ER_NMT_OPERATIONAL);
	send_node_heartbeat(NODE2_ID, ER_NMT_OPERATIONAL);

	TEST_ASSERT_TRUE(wait_for(both_children_ready, 1000u));
	TEST_ASSERT_NOT_NULL(integration_stub_find_child(CHILD_ID));
	TEST_ASSERT_NOT_NULL(integration_stub_find_child(CHILD2_ID));
	TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&s_nmt_starts));
}

static void test_identification_timeout_is_retried_and_succeeds(void)
{
	atomic_store(&s_block_identity_sdo, true);
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(identification_failed, 500u));
	atomic_store(&s_block_identity_sdo, false);

	/* A heartbeat does not cut the back-off short. */
	send_heartbeat(ER_NMT_OPERATIONAL);
	pump(500u);
	TEST_ASSERT_TRUE(identification_failed());
	TEST_ASSERT_FALSE(child_present());

	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_present, 800u));
}

/* Advance the clock until the identification of NODE_ID fails or restarts,
 * with a heartbeat every 500 ms; the time it took. */
static uint32_t time_until_failed(bool failed)
{
	uint32_t start = atomic_load(&s_now_ms);
	unsigned int step;

	for (step = 0u; step < 400u; step++) {
		if (identification_failed() == failed) {
			break;
		}
		if (step % 5u == 0u) {
			send_heartbeat(ER_NMT_OPERATIONAL);
			(void)osal_task_delay_ms(5u);
		}
		atomic_fetch_add(&s_now_ms, 100u);
		er_gateway_step(&s_gateway);
		(void)osal_task_delay_ms(1u);
	}
	TEST_ASSERT_TRUE(identification_failed() == failed);
	return atomic_load(&s_now_ms) - start;
}

static void test_silent_sdo_server_is_retried_at_the_capped_rate(void)
{
	static const uint32_t backoff_ms[] = { 1000u, 2000u, 4000u, 8000u,
					       16000u, 30000u, 30000u };
	size_t index;

	s_gateway.config.node_timeout_ms = 100000u;
	atomic_store(&s_block_identity_sdo, true);
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(identification_failed, 500u));
	for (index = 0u; index < ARRAY_SIZE(backoff_ms); index++) {
		TEST_ASSERT_UINT32_WITHIN(100u, backoff_ms[index],
					  time_until_failed(false));
		(void)time_until_failed(true);
	}

	/* A reboot is identified at once and starts the back-off over. */
	send_heartbeat(ER_NMT_BOOTUP);
	(void)osal_task_delay_ms(20u);
	pump(5u);
	TEST_ASSERT_FALSE(identification_failed());
	TEST_ASSERT_TRUE(wait_for(identification_failed, 500u));
	TEST_ASSERT_UINT32_WITHIN(100u, 1000u, time_until_failed(false));
}

static void test_bootup_identifies_two_nodes(void)
{
	const er_gateway_node_t *first;
	const er_gateway_node_t *second;

	send_node_heartbeat(NODE_ID, ER_NMT_BOOTUP);
	send_node_heartbeat(NODE2_ID, ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(both_children_ready, 1000u));
	first = er_gateway_find_node(&s_gateway, NODE_ID);
	second = er_gateway_find_node(&s_gateway, NODE2_ID);

	TEST_ASSERT_EQUAL_UINT(NODE_ID, first->node_id);
	TEST_ASSERT_EQUAL_UINT32(s_identity[1], first->vendor_id);
	TEST_ASSERT_EQUAL_UINT32(PRODUCT_CODE, first->product_code);
	TEST_ASSERT_EQUAL_UINT32(REVISION, first->revision);
	TEST_ASSERT_EQUAL_UINT32(SERIAL, first->serial);
	TEST_ASSERT_EQUAL_STRING(CHILD_ID, first->device_id);

	TEST_ASSERT_EQUAL_UINT(NODE2_ID, second->node_id);
	TEST_ASSERT_EQUAL_UINT32(s_identity2[1], second->vendor_id);
	TEST_ASSERT_EQUAL_UINT32(PRODUCT_CODE, second->product_code);
	TEST_ASSERT_EQUAL_UINT32(REVISION, second->revision);
	TEST_ASSERT_EQUAL_UINT32(SERIAL2, second->serial);
	TEST_ASSERT_EQUAL_STRING(CHILD2_ID, second->device_id);
}

static atomic_uint s_node2_identity_reads;

static void count_node2_identity_reads(hq_can_t *can,
				       const hal_can_frame_t *frame, void *user)
{
	(void)can;
	(void)user;
	if (frame->id == 0x600u + NODE2_ID && frame->len == 8u &&
	    frame->data[0] == 0x40u && frame->data[2] == 0x10u) {
		atomic_fetch_add(&s_node2_identity_reads, 1u);
	}
}

static bool second_identification_failed(void)
{
	er_gateway_node_t *node = er_gateway_find_node(&s_gateway, NODE2_ID);

	return node != NULL && node->ident_state == ER_GATEWAY_IDENT_FAILED;
}

static void test_identification_timeout_is_retried_then_failed(void)
{
	const er_gateway_node_t *silent;
	uint32_t failed_at;

	atomic_store(&s_node2_identity_reads, 0u);
	s_gateway.config.node_timeout_ms = 100000u;
	/* Node 2 is heard but its SDO server does not answer. */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_node_can,
							    s_fake2_consumer));
	TEST_ASSERT_EQUAL_INT(
		HQ_CAN_OK,
		hq_can_subscribe(&s_node_can,
				 &(hal_can_filter_t){ .id = 0u, .mask = 0u },
				 count_node2_identity_reads, NULL,
				 &s_fake2_consumer));
	send_node_heartbeat(NODE_ID, ER_NMT_BOOTUP);
	send_node_heartbeat(NODE2_ID, ER_NMT_BOOTUP);
	TEST_ASSERT_TRUE(wait_for(second_identification_failed, 500u));
	failed_at = atomic_load(&s_now_ms);
	TEST_ASSERT_TRUE(wait_for(child_ready, 1000u));

	silent = er_gateway_find_node(&s_gateway, NODE2_ID);
	TEST_ASSERT_EQUAL_UINT(2u, silent->ident_retries);
	TEST_ASSERT_EQUAL_UINT(3u, atomic_load(&s_node2_identity_reads));
	TEST_ASSERT_EQUAL_STRING("", silent->device_id);
	TEST_ASSERT_NULL(integration_stub_find_child(CHILD2_ID));

	/* Nothing until the back-off is over, then another round of three. */
	atomic_store(&s_now_ms, failed_at + 900u);
	pump(20u);
	TEST_ASSERT_EQUAL_UINT(3u, atomic_load(&s_node2_identity_reads));
	pump(300u);
	TEST_ASSERT_TRUE(second_identification_failed());
	TEST_ASSERT_EQUAL_UINT(6u, atomic_load(&s_node2_identity_reads));
}

static bool child_offline_with_state_and_event(void)
{
	return child_timed_out() && hq_integration_stub.child_state_count == 2u &&
	       hq_integration_stub.child_event_count == 1u;
}

static void test_failed_publish_is_retried_with_online_and_events(void)
{
	identify_command_node();
	send_heartbeat(ER_NMT_OPERATIONAL);
	TEST_ASSERT_TRUE(wait_for(child_online, 100u));

	/* The transport is down while the node changes, then falls silent. */
	hq_integration_stub.child_state_failures_left = 100000;
	hq_integration_stub.child_event_failures_left = 100000;
	hq_integration_stub.child_online_failures_left = 100000;
	send_state();
	send_event(1u, "ABC123");
	/* Long enough for the gateway to read the whole record. */
	pump(150u);
	atomic_fetch_add(&s_now_ms, 2000u);
	pump(30u);
	TEST_ASSERT_TRUE(child_online());
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.child_event_count);

	hq_integration_stub.child_state_failures_left = 0;
	hq_integration_stub.child_event_failures_left = 0;
	hq_integration_stub.child_online_failures_left = 0;
	TEST_ASSERT_TRUE(wait_for(child_offline_with_state_and_event, 200u));
	TEST_ASSERT_EQUAL_STRING("{\"out1\":{\"on\":true,\"level\":300}}",
				 hq_integration_stub.child_states[1]);
	TEST_ASSERT_EQUAL_STRING("tag_detected",
				 hq_integration_stub.child_event_names[0]);
	pump(200u);
	TEST_ASSERT_EQUAL_UINT(2u, hq_integration_stub.child_state_count);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.child_event_count);
}

static void test_protocol_round_trip(void)
{
	hal_can_frame_t frame;
	uint8_t node_id;
	uint8_t nmt_state;

	/* The game-master heartbeat is the CANopen heartbeat of ER_GM_NODE_ID. */
	er_proto_encode_heartbeat(&frame);
	TEST_ASSERT_EQUAL_UINT32(0x700u + ER_GM_NODE_ID, frame.id);
	TEST_ASSERT_EQUAL_UINT8(1u, frame.len);
	TEST_ASSERT_EQUAL_UINT8(ER_NMT_OPERATIONAL, frame.data[0]);
	TEST_ASSERT_TRUE(er_proto_decode_heartbeat(&frame));
	/* It is not the heartbeat of a node. */
	TEST_ASSERT_FALSE(
		er_proto_decode_node_heartbeat(&frame, &node_id, &nmt_state));
	frame.extended = true;
	TEST_ASSERT_FALSE(er_proto_decode_heartbeat(&frame));

	/* NMT start and a node's boot-up. */
	er_proto_encode_nmt(&frame, ER_NMT_CMD_START, 5u);
	TEST_ASSERT_EQUAL_UINT32(ER_ID_NMT, frame.id);
	TEST_ASSERT_EQUAL_UINT8(2u, frame.len);
	TEST_ASSERT_EQUAL_UINT8(ER_NMT_CMD_START, frame.data[0]);
	TEST_ASSERT_EQUAL_UINT8(5u, frame.data[1]);
	memset(&frame, 0, sizeof(frame));
	frame.id = 0x700u + 5u;
	frame.len = 1u;
	TEST_ASSERT_TRUE(
		er_proto_decode_node_heartbeat(&frame, &node_id, &nmt_state));
	TEST_ASSERT_EQUAL_UINT8(5u, node_id);
	TEST_ASSERT_EQUAL_UINT8(ER_NMT_BOOTUP, nmt_state);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_identification_discovery_heartbeat_state_and_timeout);
	RUN_TEST(test_unknown_product_is_an_unsupported_empty_child);
	RUN_TEST(test_other_revision_is_a_child_that_is_not_decoded);
	RUN_TEST(test_truncated_state_frame_is_ignored);
	RUN_TEST(test_lost_events_are_reported_in_the_child_state);
	RUN_TEST(test_sdo_response_frame_is_not_decoded_as_state);
	RUN_TEST(test_event_fifo_change_publishes_child_events);
	RUN_TEST(test_burst_of_events_is_published_in_order);
	RUN_TEST(test_events_queued_before_identification_are_published);
	RUN_TEST(test_lost_acknowledge_does_not_publish_twice);
	RUN_TEST(test_command_is_served_between_the_records_of_a_burst);
	RUN_TEST(test_node_reboot_in_the_middle_of_a_burst);
	RUN_TEST(test_overflow_of_the_node_is_in_the_child_state);
	RUN_TEST(test_operational_entry_tpdo_is_not_needed_for_initial_state);
	RUN_TEST(test_state_frame_is_accepted_while_the_fifo_is_read);
	RUN_TEST(test_generated_empty_uid_is_published_as_empty_text);
	RUN_TEST(test_generated_table_reads_the_event_fifo);
	RUN_TEST(test_controller_heartbeat_controls_can_forwarding);
	RUN_TEST(test_game_command_updates_entity_and_every_node);
	RUN_TEST(test_game_command_replays_to_late_and_reconnected_nodes);
	RUN_TEST(test_game_on_is_retried_after_an_sdo_timeout);
	RUN_TEST(test_game_off_is_retried_after_an_sdo_abort);
	RUN_TEST(test_game_refused_as_not_operational_waits_for_the_node);
	RUN_TEST(test_node_back_from_silence_gets_the_game_state);
	RUN_TEST(test_events_of_a_silent_node_are_read_when_it_returns);
	RUN_TEST(test_full_queue_and_a_pending_game_write_both_complete);
	RUN_TEST(test_queued_child_command_does_not_block_initial_sdo);
	RUN_TEST(test_child_command_writes_params_then_trigger);
	RUN_TEST(test_configure_writes_parameter_object);
	RUN_TEST(test_child_command_returns_sdo_abort);
	RUN_TEST(test_child_command_returns_sdo_timeout);
	RUN_TEST(test_child_command_device_state_abort_is_failsafe);
	RUN_TEST(test_child_command_data_transfer_abort_is_invalid_param);
	RUN_TEST(test_child_command_local_control_abort_is_sdo_abort);
	RUN_TEST(test_child_command_other_abort_is_sdo_abort);
	RUN_TEST(test_child_command_bad_params_are_invalid_param);
	RUN_TEST(test_child_command_unknown_name_is_unknown_command);
	RUN_TEST(test_child_command_of_a_rebooted_node_is_sdo_abort);
	RUN_TEST(test_child_command_queue_overflow_is_busy);
	RUN_TEST(test_command_waits_for_the_lock_and_is_queued);
	RUN_TEST(test_game_command_waits_for_the_lock);
	RUN_TEST(test_frame_accepted_before_a_reset_is_dropped);
	RUN_TEST(test_frames_arrive_while_the_slot_changes_its_node);
	RUN_TEST(test_table_holds_max_nodes_spread_over_the_id_range);
	RUN_TEST(test_ninth_node_is_rejected_until_a_slot_frees_up);
	RUN_TEST(test_refused_child_frees_its_slot_and_is_retried_later);
	RUN_TEST(test_oversize_child_state_is_counted_once_per_node);
	RUN_TEST(test_gateway_identifies_nodes_that_already_run);
	RUN_TEST(test_identification_timeout_is_retried_and_succeeds);
	RUN_TEST(test_silent_sdo_server_is_retried_at_the_capped_rate);
	RUN_TEST(test_bootup_identifies_two_nodes);
	RUN_TEST(test_identification_timeout_is_retried_then_failed);
	RUN_TEST(test_failed_publish_is_retried_with_online_and_events);
	RUN_TEST(test_protocol_round_trip);
	return UNITY_END();
}
