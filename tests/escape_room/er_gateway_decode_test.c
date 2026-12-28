#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "hq_can_gateway.h"
#include "hq_can_gateway_table.h"
#include "unity.h"

#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

void setUp(void)
{
}

void tearDown(void)
{
}

static void test_multi_io_output_tpdo_decodes_bool_and_uint(void)
{
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[0];
	const hq_can_gateway_tpdo_t *tpdo;
	hq_can_gateway_value_t values[2];
	size_t count = 99u;
	static const uint8_t payload[] = { 1u, 0x2cu, 0x01u, 0u, 0u };

	TEST_ASSERT_EQUAL_STRING("er_multi_io", device->device_type);
	TEST_ASSERT_EQUAL_PTR(device,
			      hq_can_gateway_find_device(hq_can_gateway_table,
							HQ_CAN_GATEWAY_TABLE_COUNT,
							device->product_code));
	tpdo = hq_can_gateway_find_tpdo(device, 0x180u + 7u, 7u);
	TEST_ASSERT_NOT_NULL(tpdo);
	TEST_ASSERT_EQUAL_UINT(1u, tpdo->number);
	TEST_ASSERT_EQUAL_UINT(5u, tpdo->size);
	TEST_ASSERT_FALSE(tpdo->event);
	TEST_ASSERT_EQUAL_UINT(2u, tpdo->field_count);
	TEST_ASSERT_EQUAL_STRING("out1", tpdo->fields[0].entity);
	TEST_ASSERT_EQUAL_STRING("on", tpdo->fields[0].field);
	TEST_ASSERT_EQUAL_STRING("level", tpdo->fields[1].field);
	TEST_ASSERT_EQUAL_UINT(1u, tpdo->fields[1].offset);

	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_OK,
			      hq_can_gateway_decode_tpdo(tpdo, payload, sizeof(payload),
							 values, ARRAY_SIZE(values), &count));
	TEST_ASSERT_EQUAL_UINT(2u, count);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_VALUE_BOOL, values[0].type);
	TEST_ASSERT_TRUE(values[0].as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_VALUE_UINT, values[1].type);
	TEST_ASSERT_EQUAL_UINT32(300u, values[1].as.uint_value);
	TEST_ASSERT_EQUAL_STRING("out1", values[1].field->entity);
	TEST_ASSERT_EQUAL_STRING("level", values[1].field->field);
}

static void test_multi_io_extended_cob_id_and_input_tpdo(void)
{
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[0];
	const hq_can_gateway_tpdo_t *tpdo;
	hq_can_gateway_value_t value;
	size_t count = 0u;
	static const uint8_t payload[] = { 1u };

	tpdo = hq_can_gateway_find_tpdo(device, 0x500u + 7u, 7u);
	TEST_ASSERT_NOT_NULL(tpdo);
	TEST_ASSERT_EQUAL_UINT(5u, tpdo->number);
	TEST_ASSERT_EQUAL_STRING("in1", tpdo->fields[0].entity);
	TEST_ASSERT_EQUAL_STRING("active", tpdo->fields[0].field);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_OK,
			      hq_can_gateway_decode_tpdo(tpdo, payload, sizeof(payload),
							 &value, 1u, &count));
	TEST_ASSERT_EQUAL_UINT(1u, count);
	TEST_ASSERT_TRUE(value.as.boolean);
	TEST_ASSERT_NULL(hq_can_gateway_find_tpdo(device, 0x500u + 8u, 7u));
}

static void test_rfid_tpdos_decode_present_and_the_uid_bytes(void)
{
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[1];
	const hq_can_gateway_tpdo_t *tpdo;
	hq_can_gateway_value_t value;
	size_t count = 0u;
	static const uint8_t present[] = { 1u };
	static const uint8_t uid[] = { 4u, 0x04u, 0xa1u, 0xb2u, 0xc3u, 0u, 0u, 0u };
	static const uint8_t too_long[] = { 8u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };

	TEST_ASSERT_EQUAL_STRING("er_rfid_node", device->device_type);
	TEST_ASSERT_EQUAL_UINT(2u, device->tpdo_count);
	tpdo = hq_can_gateway_find_tpdo(device, 0x180u + 9u, 9u);
	TEST_ASSERT_NOT_NULL(tpdo);
	TEST_ASSERT_EQUAL_UINT(1u, tpdo->size);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_OK,
			      hq_can_gateway_decode_tpdo(tpdo, present,
							 sizeof(present), &value,
							 1u, &count));
	TEST_ASSERT_TRUE(value.as.boolean);

	tpdo = hq_can_gateway_find_tpdo(device, 0x280u + 9u, 9u);
	TEST_ASSERT_NOT_NULL(tpdo);
	TEST_ASSERT_EQUAL_UINT(8u, tpdo->size);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_VALUE_HEX, tpdo->fields[0].type);
	TEST_ASSERT_EQUAL_UINT(8u, tpdo->fields[0].size);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_OK,
			      hq_can_gateway_decode_tpdo(tpdo, uid, sizeof(uid),
							 &value, 1u, &count));
	TEST_ASSERT_EQUAL_UINT(4u, value.as.bytes.length);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(&uid[1], value.as.bytes.data, 4u);

	/* A length beyond the field is not shortened. */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_INVALID_VALUE,
			      hq_can_gateway_decode_tpdo(tpdo, too_long,
							 sizeof(too_long), &value,
							 1u, &count));
}

static void test_rfid_event_definitions_include_code_and_data_layout(void)
{
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[1];
	const hq_can_gateway_event_t *event;

	event = hq_can_gateway_find_event(device, "rfid", 1u);
	TEST_ASSERT_NOT_NULL(event);
	TEST_ASSERT_EQUAL_UINT(0x2400u, event->index);
	TEST_ASSERT_EQUAL_STRING("tag_detected", event->name);
	TEST_ASSERT_EQUAL_UINT(1u, event->field_count);
	TEST_ASSERT_EQUAL_STRING("uid", event->fields[0].field);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_VALUE_HEX, event->fields[0].type);
	TEST_ASSERT_EQUAL_UINT(0u, event->fields[0].offset);
	TEST_ASSERT_EQUAL_UINT(HQ_CAN_GATEWAY_EVENT_DATA_SIZE,
			       event->fields[0].size);
	event = hq_can_gateway_find_event(device, "rfid", 2u);
	TEST_ASSERT_NOT_NULL(event);
	TEST_ASSERT_EQUAL_STRING("tag_removed", event->name);
	TEST_ASSERT_EQUAL_UINT(0u, event->field_count);
	TEST_ASSERT_NULL(event->fields);
	TEST_ASSERT_NULL(hq_can_gateway_find_event(device, "rfid", 3u));
	TEST_ASSERT_NULL(hq_can_gateway_find_event(device, "other", 1u));
}

static void test_decode_rejects_truncation_and_insufficient_output(void)
{
	const hq_can_gateway_tpdo_t *tpdo =
		hq_can_gateway_find_tpdo(&hq_can_gateway_table[0], 0x181u, 1u);
	hq_can_gateway_value_t values[2];
	size_t count = 99u;
	static const uint8_t payload[] = { 1u, 100u, 0u, 0u, 0u };

	TEST_ASSERT_NOT_NULL(tpdo);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_INVALID_LENGTH,
			      hq_can_gateway_decode_tpdo(tpdo, payload, 4u, values,
							 ARRAY_SIZE(values), &count));
	TEST_ASSERT_EQUAL_UINT(0u, count);
	count = 99u;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_NO_RESOURCE,
			      hq_can_gateway_decode_tpdo(tpdo, payload, sizeof(payload),
							 values, 1u, &count));
	TEST_ASSERT_EQUAL_UINT(0u, count);
	TEST_ASSERT_NULL(hq_can_gateway_find_device(hq_can_gateway_table,
						   HQ_CAN_GATEWAY_TABLE_COUNT, 0u));
}

static void test_int_float_and_enum_values_are_typed(void)
{
	static const char *const names[] = { "off", "on" };
	static const hq_can_gateway_tpdo_field_t scalar_fields[] = {
		{ .entity = "demo", .field = "signed", .type = HQ_CAN_GATEWAY_VALUE_INT,
		  .offset = 0u, .size = 4u },
		{ .entity = "demo", .field = "ratio", .type = HQ_CAN_GATEWAY_VALUE_FLOAT,
		  .offset = 4u, .size = 4u },
	};
	static const hq_can_gateway_tpdo_t scalar_tpdo = {
		.number = 1u, .cob_id_base = 0x180u, .size = 8u,
		.fields = scalar_fields, .field_count = ARRAY_SIZE(scalar_fields),
	};
	static const hq_can_gateway_tpdo_field_t enum_field = {
		.entity = "demo", .field = "mode", .type = HQ_CAN_GATEWAY_VALUE_ENUM,
		.offset = 0u, .size = 1u, .enum_values = names,
		.enum_value_count = ARRAY_SIZE(names),
	};
	static const hq_can_gateway_tpdo_t enum_tpdo = {
		.number = 1u, .cob_id_base = 0x180u, .size = 1u,
		.fields = &enum_field, .field_count = 1u,
	};
	static const uint8_t scalars[] = { 0xfeu, 0xffu, 0xffu, 0xffu,
					   0u, 0u, 0xc0u, 0x3fu };
	static const uint8_t enum_payload[] = { 1u };
	static const uint8_t invalid_enum[] = { 2u };
	hq_can_gateway_value_t values[2];
	size_t count = 0u;

	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_OK,
			      hq_can_gateway_decode_tpdo(&scalar_tpdo, scalars,
							 sizeof(scalars), values,
							 ARRAY_SIZE(values), &count));
	TEST_ASSERT_EQUAL_INT32(-2, values[0].as.int_value);
	TEST_ASSERT_EQUAL_FLOAT(1.5f, values[1].as.float_value);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_OK,
			      hq_can_gateway_decode_tpdo(&enum_tpdo, enum_payload,
							 sizeof(enum_payload), values, 1u, &count));
	TEST_ASSERT_EQUAL_UINT32(1u, values[0].as.enum_value.index);
	TEST_ASSERT_EQUAL_STRING("on", values[0].as.enum_value.name);
	count = 99u;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_DECODE_INVALID_VALUE,
			      hq_can_gateway_decode_tpdo(&enum_tpdo, invalid_enum,
							 sizeof(invalid_enum), values,
							 1u, &count));
	TEST_ASSERT_EQUAL_UINT(0u, count);
}

static void test_command_and_parameter_descriptors_carry_sdo_layout(void)
{
	const hq_can_gateway_device_t *device = &hq_can_gateway_table[0];
	const hq_can_gateway_command_t *command = &device->commands[0];

	TEST_ASSERT_EQUAL_STRING("out1.set", command->wire_name);
	TEST_ASSERT_EQUAL_UINT(0x2200u, command->index);
	TEST_ASSERT_EQUAL_UINT(2u, command->param_count);
	TEST_ASSERT_EQUAL_STRING("on", command->params[0].name);
	TEST_ASSERT_EQUAL_UINT(2u, command->params[0].subindex);
	TEST_ASSERT_EQUAL_UINT(1u, command->params[0].size);
	TEST_ASSERT_TRUE(command->params[0].required);
	TEST_ASSERT_EQUAL_STRING("level", command->params[1].name);
	TEST_ASSERT_EQUAL_UINT(3u, command->params[1].subindex);
	TEST_ASSERT_EQUAL_UINT(4u, command->params[1].size);
	TEST_ASSERT_FALSE(command->params[1].required);
	TEST_ASSERT_EQUAL_STRING("out1.invert", device->parameters[0].wire_name);
	TEST_ASSERT_EQUAL_UINT(0x2300u, device->parameters[0].index);
	TEST_ASSERT_EQUAL_UINT(1u, device->parameters[0].field.subindex);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_GATEWAY_VALUE_BOOL,
			      device->parameters[0].field.type);
	TEST_ASSERT_EQUAL_STRING("out1.failsafe", device->parameters[1].wire_name);
	TEST_ASSERT_EQUAL_UINT(3u, device->parameters[1].field.enum_value_count);
	TEST_ASSERT_EQUAL_STRING("hold",
				 device->parameters[1].field.enum_values[2]);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_multi_io_output_tpdo_decodes_bool_and_uint);
	RUN_TEST(test_multi_io_extended_cob_id_and_input_tpdo);
	RUN_TEST(test_rfid_tpdos_decode_present_and_the_uid_bytes);
	RUN_TEST(test_rfid_event_definitions_include_code_and_data_layout);
	RUN_TEST(test_decode_rejects_truncation_and_insufficient_output);
	RUN_TEST(test_int_float_and_enum_values_are_typed);
	RUN_TEST(test_command_and_parameter_descriptors_carry_sdo_layout);
	return UNITY_END();
}
