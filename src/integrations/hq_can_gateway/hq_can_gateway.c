#include "hq_can_gateway.h"

#include <string.h>

typedef char hq_can_gateway_float_is_32_bit[sizeof(float) == 4u ? 1 : -1];

static uint32_t read_uint(const uint8_t *data, uint8_t width)
{
	uint32_t value = 0u;
	uint8_t index;

	for (index = 0u; index < width; index++) {
		value |= (uint32_t)data[index] << (index * 8u);
	}
	return value;
}

static bool valid_width(hq_can_gateway_value_type_t type, uint8_t width)
{
	switch (type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		return width == 1u;
	case HQ_CAN_GATEWAY_VALUE_UINT:
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		return width == 1u || width == 2u || width == 4u;
	case HQ_CAN_GATEWAY_VALUE_INT:
	case HQ_CAN_GATEWAY_VALUE_FLOAT:
		return width == 4u;
	case HQ_CAN_GATEWAY_VALUE_STRING:
	case HQ_CAN_GATEWAY_VALUE_BYTES:
		return width > 0u;
	case HQ_CAN_GATEWAY_VALUE_HEX:
		return width > 1u && width <= HQ_CAN_GATEWAY_HEX_MAX_LEN + 1u;
	default:
		return false;
	}
}

const hq_can_gateway_device_t *
hq_can_gateway_find_device(const hq_can_gateway_device_t *devices,
			   size_t device_count, uint32_t product_code)
{
	size_t index;

	if (devices == NULL) {
		return NULL;
	}
	for (index = 0u; index < device_count; index++) {
		if (devices[index].product_code == product_code) {
			return &devices[index];
		}
	}
	return NULL;
}

const hq_can_gateway_tpdo_t *
hq_can_gateway_find_tpdo(const hq_can_gateway_device_t *device, uint32_t can_id,
			 uint8_t node_id)
{
	size_t index;

	if (device == NULL || node_id == 0u ||
	    node_id > HQ_CAN_GATEWAY_NODE_ID_MAX ||
	    (device->tpdo_count > 0u && device->tpdos == NULL)) {
		return NULL;
	}
	for (index = 0u; index < device->tpdo_count; index++) {
		const hq_can_gateway_tpdo_t *tpdo = device->tpdos[index];

		if (tpdo != NULL &&
		    (uint32_t)tpdo->cob_id_base + node_id == can_id) {
			return tpdo;
		}
	}
	return NULL;
}

hq_can_gateway_decode_result_t
hq_can_gateway_decode_tpdo(const hq_can_gateway_tpdo_t *tpdo,
			   const uint8_t *data, size_t data_length,
			   hq_can_gateway_value_t *values, size_t values_capacity,
			   size_t *value_count)
{
	size_t index;

	if (value_count == NULL) {
		return HQ_CAN_GATEWAY_DECODE_INVALID_ARGUMENT;
	}
	*value_count = 0u;
	if (tpdo == NULL || data == NULL ||
	    (tpdo->field_count > 0u && values == NULL) ||
	    (tpdo->field_count > 0u && tpdo->fields == NULL)) {
		return HQ_CAN_GATEWAY_DECODE_INVALID_ARGUMENT;
	}
	if (tpdo->field_count > values_capacity) {
		return HQ_CAN_GATEWAY_DECODE_NO_RESOURCE;
	}
	if (data_length < tpdo->size) {
		return HQ_CAN_GATEWAY_DECODE_INVALID_LENGTH;
	}
	for (index = 0u; index < tpdo->field_count; index++) {
		const hq_can_gateway_tpdo_field_t *field = &tpdo->fields[index];

		if (!valid_width(field->type, field->size)) {
			return HQ_CAN_GATEWAY_DECODE_INVALID_VALUE;
		}
		if (field->offset > tpdo->size ||
		    field->size > (size_t)tpdo->size - field->offset ||
		    field->offset > data_length ||
		    field->size > data_length - field->offset) {
			return HQ_CAN_GATEWAY_DECODE_INVALID_LENGTH;
		}
	}

	for (index = 0u; index < tpdo->field_count; index++) {
		const hq_can_gateway_tpdo_field_t *field = &tpdo->fields[index];
		const uint8_t *source = data + field->offset;
		hq_can_gateway_value_t *value = &values[index];
		uint32_t raw;

		memset(value, 0, sizeof(*value));
		value->field = field;
		value->type = field->type;
		switch (field->type) {
		case HQ_CAN_GATEWAY_VALUE_BOOL:
			value->as.boolean = source[0] != 0u;
			break;
		case HQ_CAN_GATEWAY_VALUE_UINT:
			value->as.uint_value = read_uint(source, field->size);
			break;
		case HQ_CAN_GATEWAY_VALUE_INT:
			raw = read_uint(source, field->size);
			if (raw <= (uint32_t)INT32_MAX) {
				value->as.int_value = (int32_t)raw;
			} else {
				value->as.int_value =
					-1 - (int32_t)(UINT32_MAX - raw);
			}
			break;
		case HQ_CAN_GATEWAY_VALUE_FLOAT:
			raw = read_uint(source, field->size);
			memcpy(&value->as.float_value, &raw, sizeof(raw));
			break;
		case HQ_CAN_GATEWAY_VALUE_STRING: {
			const char *terminator =
				memchr(source, '\0', field->size);

			value->as.string.data = (const char *)source;
			value->as.string.length =
				terminator == NULL ? field->size :
						     (size_t)(terminator -
							      (const char *)source);
			break;
		}
		case HQ_CAN_GATEWAY_VALUE_ENUM:
			raw = read_uint(source, field->size);
			if (field->enum_values == NULL ||
			    raw >= field->enum_value_count ||
			    field->enum_values[raw] == NULL) {
				return HQ_CAN_GATEWAY_DECODE_INVALID_VALUE;
			}
			value->as.enum_value.index = raw;
			value->as.enum_value.name = field->enum_values[raw];
			break;
		case HQ_CAN_GATEWAY_VALUE_BYTES:
			value->as.bytes.data = source;
			value->as.bytes.length = field->size;
			break;
		case HQ_CAN_GATEWAY_VALUE_HEX:
			if (source[0] >= field->size) {
				return HQ_CAN_GATEWAY_DECODE_INVALID_VALUE;
			}
			value->as.bytes.data = source + 1;
			value->as.bytes.length = source[0];
			break;
		default:
			return HQ_CAN_GATEWAY_DECODE_INVALID_VALUE;
		}
	}
	*value_count = tpdo->field_count;
	return HQ_CAN_GATEWAY_DECODE_OK;
}

const hq_can_gateway_event_t *
hq_can_gateway_find_event(const hq_can_gateway_device_t *device,
			  const char *entity, uint8_t code)
{
	size_t index;

	if (device == NULL || entity == NULL || code == 0u ||
	    (device->event_count > 0u && device->events == NULL)) {
		return NULL;
	}
	for (index = 0u; index < device->event_count; index++) {
		const hq_can_gateway_event_t *event = device->events[index];

		if (event != NULL && event->code == code && event->entity != NULL &&
		    strcmp(event->entity, entity) == 0) {
			return event;
		}
	}
	return NULL;
}
