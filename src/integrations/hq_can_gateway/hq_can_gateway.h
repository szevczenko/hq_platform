#ifndef HQ_CAN_GATEWAY_H
#define HQ_CAN_GATEWAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_CAN_GATEWAY_NODE_ID_MAX 127u

typedef enum hq_can_gateway_value_type {
	HQ_CAN_GATEWAY_VALUE_BOOL = 0,
	HQ_CAN_GATEWAY_VALUE_UINT,
	HQ_CAN_GATEWAY_VALUE_INT,
	HQ_CAN_GATEWAY_VALUE_FLOAT,
	HQ_CAN_GATEWAY_VALUE_STRING,
	HQ_CAN_GATEWAY_VALUE_ENUM,
	HQ_CAN_GATEWAY_VALUE_BYTES,
	/** A length byte and that many raw bytes; published as lowercase hex. */
	HQ_CAN_GATEWAY_VALUE_HEX
} hq_can_gateway_value_type_t;

/** Most raw bytes a #HQ_CAN_GATEWAY_VALUE_HEX field holds (an RFID uid). */
#define HQ_CAN_GATEWAY_HEX_MAX_LEN 7u

typedef struct hq_can_gateway_tpdo_field {
	const char *entity;
	const char *field;
	hq_can_gateway_value_type_t type;
	uint8_t offset;
	uint8_t size;
	uint16_t sdo_index;
	uint8_t sdo_subindex;
	const char *const *enum_values;
	size_t enum_value_count;
} hq_can_gateway_tpdo_field_t;

typedef struct hq_can_gateway_tpdo {
	uint8_t number;
	uint16_t cob_id_base;
	uint8_t size;
	bool event;
	const hq_can_gateway_tpdo_field_t *fields;
	size_t field_count;
} hq_can_gateway_tpdo_t;

/** Data bytes of an event record read by SDO. */
#define HQ_CAN_GATEWAY_EVENT_DATA_SIZE 8u
/** Data bytes of an event record that travels in a TPDO. */
#define HQ_CAN_GATEWAY_EVENT_TPDO_DATA_SIZE 6u
/** Event FIFO TPDO: uint32 seq of the newest event, uint16 events lost. */
#define HQ_CAN_GATEWAY_FIFO_TPDO_SIZE 6u

typedef struct hq_can_gateway_event {
	uint16_t index;
	const char *entity;
	const char *name;
	uint8_t code;
	const hq_can_gateway_tpdo_field_t *fields;
	size_t field_count;
} hq_can_gateway_event_t;

typedef struct hq_can_gateway_field {
	const char *name;
	hq_can_gateway_value_type_t type;
	uint16_t size;
	uint8_t subindex;
	bool required;
	const char *const *enum_values;
	size_t enum_value_count;
} hq_can_gateway_field_t;

typedef struct hq_can_gateway_command {
	const char *wire_name;
	uint16_t index;
	const hq_can_gateway_field_t *params;
	size_t param_count;
} hq_can_gateway_command_t;

typedef struct hq_can_gateway_parameter {
	const char *wire_name;
	uint16_t index;
	hq_can_gateway_field_t field;
} hq_can_gateway_parameter_t;

typedef struct hq_can_gateway_device {
	uint32_t product_code;
	/** Contract revision the tables were generated from (0x1018:3). */
	uint32_t revision;
	const char *device_type;
	const char *meta_entities_json;
	const hq_can_gateway_tpdo_t *const *tpdos;
	size_t tpdo_count;
	/** COB-ID base of the TPDO of the event FIFO (newest seq, lost count);
	 *  0: the device has no events. Not part of @c tpdos. */
	uint16_t event_fifo_cob_id_base;
	const hq_can_gateway_command_t *commands;
	size_t command_count;
	const hq_can_gateway_parameter_t *parameters;
	size_t parameter_count;
	const hq_can_gateway_event_t *const *events;
	size_t event_count;
} hq_can_gateway_device_t;

typedef struct hq_can_gateway_string_value {
	const char *data;
	size_t length;
} hq_can_gateway_string_value_t;

typedef struct hq_can_gateway_bytes_value {
	const uint8_t *data;
	size_t length;
} hq_can_gateway_bytes_value_t;

typedef struct hq_can_gateway_enum_value {
	uint32_t index;
	const char *name;
} hq_can_gateway_enum_value_t;

typedef struct hq_can_gateway_value {
	const hq_can_gateway_tpdo_field_t *field;
	hq_can_gateway_value_type_t type;
	union {
		bool boolean;
		uint32_t uint_value;
		int32_t int_value;
		float float_value;
		hq_can_gateway_string_value_t string;
		hq_can_gateway_enum_value_t enum_value;
		hq_can_gateway_bytes_value_t bytes;
	} as;
} hq_can_gateway_value_t;

typedef enum hq_can_gateway_decode_result {
	HQ_CAN_GATEWAY_DECODE_OK = 0,
	HQ_CAN_GATEWAY_DECODE_INVALID_ARGUMENT = -1,
	HQ_CAN_GATEWAY_DECODE_INVALID_LENGTH = -2,
	HQ_CAN_GATEWAY_DECODE_NO_RESOURCE = -3,
	HQ_CAN_GATEWAY_DECODE_INVALID_VALUE = -4
} hq_can_gateway_decode_result_t;

const hq_can_gateway_device_t *
hq_can_gateway_find_device(const hq_can_gateway_device_t *devices,
			   size_t device_count, uint32_t product_code);

/** Find the TPDO whose base COB-ID plus node_id equals can_id. */
const hq_can_gateway_tpdo_t *
hq_can_gateway_find_tpdo(const hq_can_gateway_device_t *device, uint32_t can_id,
			 uint8_t node_id);

/**
 * Decode one TPDO payload into caller-owned values. String, bytes and enum
 * names refer to the payload or static table and remain owned by the caller's
 * input or the generated table. On failure, value_count is set to zero.
 */
hq_can_gateway_decode_result_t
hq_can_gateway_decode_tpdo(const hq_can_gateway_tpdo_t *tpdo,
			   const uint8_t *data, size_t data_length,
			   hq_can_gateway_value_t *values, size_t values_capacity,
			   size_t *value_count);

/** Find an event definition by entity and its one-based CANopen event code. */
const hq_can_gateway_event_t *
hq_can_gateway_find_event(const hq_can_gateway_device_t *device,
			  const char *entity, uint8_t code);

#ifdef __cplusplus
}
#endif

#endif /* HQ_CAN_GATEWAY_H */
