#include "hq_entity_canopen.h"

#include <stdlib.h>
#include <string.h>

#include "301/CO_ODinterface.h"
#include "CANopen.h"
#include "hq_config.h"
#include "osal_log.h"

#ifdef ESP_PLATFORM
#include "esp_random.h"
#else
#include <sys/random.h>
#include <time.h>
#endif

#ifndef CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO
#define CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO 8
#endif

#define HQ_ENTITY_CANOPEN_STATE_BASE 0x2100u
#define HQ_ENTITY_CANOPEN_COMMAND_BASE 0x2200u
#define HQ_ENTITY_CANOPEN_PARAMETER_BASE 0x2300u
#define HQ_ENTITY_CANOPEN_IDENTITY_INDEX 0x1018u
#define HQ_ENTITY_CANOPEN_SDO_CLIENT_INDEX 0x1280u
#define HQ_ENTITY_CANOPEN_SDO_CLIENT_NODE_ID_SUBINDEX 3u
#define HQ_ENTITY_CANOPEN_GAME_ACTIVE_INDEX 0x2001u
#define HQ_ENTITY_CANOPEN_FAILSAFE_INDEX 0x2002u
#define HQ_ENTITY_CANOPEN_RESET_INDEX 0x2003u
#define HQ_ENTITY_CANOPEN_FIFO_INDEX 0x2004u
/* Subindices of the event FIFO object. */
#define HQ_ENTITY_CANOPEN_FIFO_SEQ 1u
#define HQ_ENTITY_CANOPEN_FIFO_ENTITY 2u
#define HQ_ENTITY_CANOPEN_FIFO_CODE 3u
#define HQ_ENTITY_CANOPEN_FIFO_LENGTH 4u
#define HQ_ENTITY_CANOPEN_FIFO_DATA 5u
#define HQ_ENTITY_CANOPEN_FIFO_ACK 6u
#define HQ_ENTITY_CANOPEN_FIFO_NEWEST 7u
#define HQ_ENTITY_CANOPEN_FIFO_LOST 8u
#define HQ_ENTITY_CANOPEN_FIFO_BOOT_ID 9u
#define HQ_ENTITY_CANOPEN_TPDO_COMMUNICATION_BASE 0x1800u
#define HQ_ENTITY_CANOPEN_TPDO_MAPPING_BASE 0x1A00u
/* Data bytes of a FIFO record, and of a string field in it. */
#define HQ_ENTITY_CANOPEN_EVENT_RECORD_DATA_SIZE 8u
#define HQ_ENTITY_CANOPEN_EVENT_STRING_SIZE 6u
/* A uid in the dictionary: one length byte and the raw bytes. */
#define HQ_ENTITY_CANOPEN_UID_MAX_LEN 7u
#define HQ_ENTITY_CANOPEN_UID_SIZE (1u + HQ_ENTITY_CANOPEN_UID_MAX_LEN)
#define HQ_ENTITY_CANOPEN_MAX_MAPPED_ITEMS 256u

extern OD_t *OD;

typedef struct hq_entity_canopen_context hq_entity_canopen_context_t;

typedef struct {
	hq_entity_canopen_context_t *adapter;
	const hq_entity_command_desc_t *command;
	OD_entry_t *entry;
	OD_extension_t extension;
	uint8_t *written;
} hq_entity_canopen_command_binding_t;

typedef struct {
	hq_entity_canopen_context_t *adapter;
	const hq_entity_desc_t *entity;
	const hq_entity_field_desc_t *field;
	OD_entry_t *entry;
	OD_extension_t extension;
	/* Scratch for one SDO write; the entity runtime keeps its own copy. */
	char *string_data;
	size_t string_capacity;
	bool save_pending; /**< Written over SDO, not yet in the store */
	bool save_failed;
} hq_entity_canopen_parameter_binding_t;

typedef struct {
	const char *wire_name;
	hq_entity_value_t *values;
	size_t count;
	uint8_t *strings;
} hq_entity_canopen_command_slot_t;

typedef struct {
	uint32_t seq;
	uint8_t entity;
	uint8_t code;
	uint8_t length;
	uint8_t data[HQ_ENTITY_CANOPEN_EVENT_RECORD_DATA_SIZE];
} hq_entity_canopen_event_t;

struct hq_entity_canopen_context {
	hq_entity_t *dev;
	hq_entity_canopen_config_t config;
	CO_t *co;
	hq_entity_canopen_command_binding_t *commands;
	size_t command_count;
	hq_entity_canopen_parameter_binding_t *parameters;
	size_t parameter_count;
	hq_entity_canopen_command_slot_t *slots;
	size_t queue_size;
	size_t queue_head;
	size_t queue_tail;
	size_t queue_count;
	size_t max_command_params;
	size_t max_command_string;
	OD_entry_t *game_entry;
	OD_extension_t game_extension;
	OD_entry_t *reset_entry;
	OD_extension_t reset_extension;
	/* NULL for a device without events. */
	OD_entry_t *fifo_entry;
	OD_extension_t fifo_extension;
	hq_entity_canopen_event_t fifo[CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO];
	size_t fifo_oldest;
	size_t fifo_count;
	uint32_t fifo_seq; /* of the newest queued event; 0: none yet */
	uint32_t events_lost;
	bool callbacks_registered;
	bool od_error;
	bool stepped;
	bool started;
	uint32_t rejected_uids;
	uint32_t param_save_failures;
	uint32_t last_step_ms;
};

static hq_entity_canopen_context_t s_adapter;

static void keep_first_error(hq_entity_canopen_result_t *first,
			     hq_entity_canopen_result_t result)
{
	if (*first == HQ_ENTITY_CANOPEN_OK && result != HQ_ENTITY_CANOPEN_OK) {
		*first = result;
	}
}

static bool find_entity_index(const hq_entity_t *dev, const char *id,
			      size_t *result)
{
	size_t index;

	if (id == NULL) {
		return false;
	}
	for (index = 0; index < dev->desc->entity_count; index++) {
		if (strcmp(dev->desc->entities[index].id, id) == 0) {
			*result = index;
			return true;
		}
	}
	return false;
}

/* Implicit device commands have no command record in the dictionary. */
static bool is_implicit_command(const hq_entity_command_desc_t *command)
{
	return command->wire_name != NULL &&
	       (strcmp(command->wire_name, "configure") == 0 ||
		strcmp(command->wire_name, "game") == 0 ||
		strcmp(command->wire_name, "reset") == 0);
}

static size_t count_commands(const hq_entity_device_desc_t *desc)
{
	size_t count = 0u;
	size_t index;

	for (index = 0; index < desc->command_count; index++) {
		if (!is_implicit_command(&desc->commands[index])) {
			count++;
		}
	}
	for (index = 0; index < desc->entity_count; index++) {
		count += desc->entities[index].command_count;
	}
	return count;
}

static size_t count_parameters(const hq_entity_device_desc_t *desc)
{
	size_t count = desc->parameter_count;
	size_t index;

	for (index = 0; index < desc->entity_count; index++) {
		count += desc->entities[index].parameter_count;
	}
	return count;
}

/* The string state and event field "uid" travels as raw bytes. */
static bool is_uid_field(const hq_entity_field_desc_t *field)
{
	return field->type == HQ_ENTITY_VALUE_STRING && field->id != NULL &&
	       strcmp(field->id, "uid") == 0;
}

static bool has_uid_state(const hq_entity_desc_t *entity)
{
	size_t index;

	for (index = 0; index < entity->state_count; index++) {
		if (is_uid_field(&entity->state[index])) {
			return true;
		}
	}
	return false;
}

/* The uid fills a TPDO of its own, after the one of the other state fields. */
static size_t entity_tpdo_count(const hq_entity_desc_t *entity)
{
	if (entity->state_count == 0u) {
		return 0u;
	}
	return has_uid_state(entity) && entity->state_count > 1u ? 2u : 1u;
}

/* One-based number of the first or, with last set, last TPDO of an entity. */
static size_t tpdo_number(const hq_entity_device_desc_t *desc,
			  size_t entity_index, bool last)
{
	size_t index;
	size_t number = 0u;

	for (index = 0; index < entity_index; index++) {
		number += entity_tpdo_count(&desc->entities[index]);
	}
	return number + (last ? entity_tpdo_count(&desc->entities[entity_index]) :
				1u);
}

static size_t enum_width(size_t value_count)
{
	if (value_count <= 0x100u) {
		return 1u;
	}
	if (value_count <= 0x10000u) {
		return 2u;
	}
	return 4u;
}

static size_t field_width(const hq_entity_field_desc_t *field,
			  size_t string_size)
{
	switch (field->type) {
	case HQ_ENTITY_VALUE_BOOL:
		return 1u;
	case HQ_ENTITY_VALUE_UINT:
	case HQ_ENTITY_VALUE_INT:
	case HQ_ENTITY_VALUE_FLOAT:
		return 4u;
	case HQ_ENTITY_VALUE_ENUM:
		return enum_width(field->enum_value_count);
	case HQ_ENTITY_VALUE_STRING:
		return string_size;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return 0u;
	}
}

static uint32_t read_uint(const uint8_t *data, size_t width)
{
	uint32_t value = 0u;
	size_t index;

	for (index = 0; index < width; index++) {
		value |= (uint32_t)data[index] << (index * 8u);
	}
	return value;
}

static void write_uint(uint8_t *data, size_t width, uint32_t value)
{
	size_t index;

	for (index = 0; index < width; index++) {
		data[index] = (uint8_t)(value >> (index * 8u));
	}
}

static ODR_t encode_value(uint8_t *destination, size_t capacity,
			  const hq_entity_field_desc_t *field,
			  const hq_entity_value_t *value, size_t string_size,
			  bool terminate_string)
{
	size_t width = field_width(field, string_size);
	size_t index;

	if (width == 0u || value->type != field->type) {
		return ODR_TYPE_MISMATCH;
	}
	if (field->type == HQ_ENTITY_VALUE_STRING) {
		size_t length;
		size_t required = width + (terminate_string ? 1u : 0u);

		if (value->as.string == NULL) {
			return ODR_INVALID_VALUE;
		}
		length = strlen(value->as.string);
		if (length > width) {
			return ODR_DATA_LONG;
		}
		if (capacity < required) {
			return ODR_DEV_INCOMPAT;
		}
		memset(destination, 0, required);
		memcpy(destination, value->as.string, length);
		return ODR_OK;
	}
	if (capacity < width) {
		return ODR_DEV_INCOMPAT;
	}
	switch (field->type) {
	case HQ_ENTITY_VALUE_BOOL:
		destination[0] = value->as.boolean ? 1u : 0u;
		break;
	case HQ_ENTITY_VALUE_UINT:
		write_uint(destination, width, value->as.uint_value);
		break;
	case HQ_ENTITY_VALUE_INT:
		write_uint(destination, width, (uint32_t)value->as.int_value);
		break;
	case HQ_ENTITY_VALUE_FLOAT: {
		uint32_t bits;

		memcpy(&bits, &value->as.float_value, sizeof(bits));
		write_uint(destination, width, bits);
		break;
	}
	case HQ_ENTITY_VALUE_ENUM:
		if (value->as.string == NULL) {
			return ODR_INVALID_VALUE;
		}
		for (index = 0; index < field->enum_value_count; index++) {
			if (field->enum_values[index] != NULL &&
			    strcmp(field->enum_values[index], value->as.string) == 0) {
				write_uint(destination, width, (uint32_t)index);
				return ODR_OK;
			}
		}
		return ODR_INVALID_VALUE;
	case HQ_ENTITY_VALUE_NONE:
	case HQ_ENTITY_VALUE_STRING:
	default:
		return ODR_TYPE_MISMATCH;
	}
	return ODR_OK;
}

static int hex_digit(char digit)
{
	if (digit >= '0' && digit <= '9') {
		return digit - '0';
	}
	if (digit >= 'a' && digit <= 'f') {
		return digit - 'a' + 10;
	}
	if (digit >= 'A' && digit <= 'F') {
		return digit - 'A' + 10;
	}
	return -1;
}

/*
 * Hex text to length and raw bytes. A uid that is too long or not hex leaves
 * the length zero: it is refused as a whole, never shortened.
 */
static bool encode_uid(const char *text,
		       uint8_t wire[HQ_ENTITY_CANOPEN_UID_SIZE])
{
	size_t length = text != NULL ? strlen(text) : 1u;
	size_t index;

	memset(wire, 0, HQ_ENTITY_CANOPEN_UID_SIZE);
	if (length % 2u != 0u || length > 2u * HQ_ENTITY_CANOPEN_UID_MAX_LEN) {
		return false;
	}
	for (index = 0; index < length / 2u; index++) {
		int high = hex_digit(text[index * 2u]);
		int low = hex_digit(text[index * 2u + 1u]);

		if (high < 0 || low < 0) {
			memset(wire, 0, HQ_ENTITY_CANOPEN_UID_SIZE);
			return false;
		}
		wire[index + 1u] = (uint8_t)((high << 4) | low);
	}
	wire[0] = (uint8_t)(length / 2u);
	return true;
}

static ODR_t decode_value(const OD_stream_t *stream,
			  const hq_entity_field_desc_t *field,
			  char *string_destination, size_t string_capacity,
			  hq_entity_value_t *value)
{
	size_t width = field_width(field, stream->dataLength);
	const uint8_t *source = stream->dataOrig;
	uint32_t raw;

	memset(value, 0, sizeof(*value));
	value->id = field->id;
	value->type = field->type;
	if (source == NULL || width == 0u) {
		return ODR_TYPE_MISMATCH;
	}
	if (field->type == HQ_ENTITY_VALUE_STRING) {
		const char *terminator;
		size_t length;

		if (string_destination == NULL || string_capacity <= width) {
			return ODR_NO_RESOURCE;
		}
		terminator = memchr(source, '\0', width + 1u);
		if (terminator == NULL) {
			return ODR_DATA_LONG;
		}
		length = (size_t)(terminator - (const char *)source);
		memcpy(string_destination, source, length + 1u);
		value->as.string = string_destination;
		return ODR_OK;
	}
	if (stream->dataLength != width) {
		return ODR_TYPE_MISMATCH;
	}
	raw = read_uint(source, width);
	switch (field->type) {
	case HQ_ENTITY_VALUE_BOOL:
		if (raw > 1u) {
			return ODR_INVALID_VALUE;
		}
		value->as.boolean = raw != 0u;
		break;
	case HQ_ENTITY_VALUE_UINT:
		value->as.uint_value = raw;
		break;
	case HQ_ENTITY_VALUE_INT:
		value->as.int_value = (int32_t)raw;
		break;
	case HQ_ENTITY_VALUE_FLOAT: {
		uint32_t bits = raw;

		memcpy(&value->as.float_value, &bits, sizeof(bits));
		break;
	}
	case HQ_ENTITY_VALUE_ENUM:
		if (raw >= field->enum_value_count ||
		    field->enum_values[raw] == NULL) {
			return ODR_INVALID_VALUE;
		}
		value->as.string = field->enum_values[raw];
		break;
	case HQ_ENTITY_VALUE_NONE:
	case HQ_ENTITY_VALUE_STRING:
	default:
		return ODR_TYPE_MISMATCH;
	}
	return ODR_OK;
}

static ODR_t store_original(OD_entry_t *entry, uint8_t subindex,
			    const hq_entity_field_desc_t *field,
			    const hq_entity_value_t *value)
{
	OD_IO_t io;
	ODR_t result = OD_getSub(entry, subindex, &io, true);
	size_t width;

	if (result != ODR_OK) {
		return result;
	}
	if (io.stream.dataOrig == NULL) {
		return ODR_SUB_NOT_EXIST;
	}
	width = field_width(field, io.stream.dataLength);
	if (field->type != HQ_ENTITY_VALUE_STRING &&
	    io.stream.dataLength != width) {
		return ODR_TYPE_MISMATCH;
	}
	return encode_value(io.stream.dataOrig, io.stream.dataLength +
					 (field->type == HQ_ENTITY_VALUE_STRING ? 1u : 0u),
			    field, value, io.stream.dataLength, true);
}

/* Write one state field; a refused uid is stored empty and counted. */
static ODR_t store_state(hq_entity_canopen_context_t *adapter,
			 OD_entry_t *entry, uint8_t subindex,
			 const hq_entity_field_desc_t *field,
			 const hq_entity_value_t *value)
{
	uint8_t wire[HQ_ENTITY_CANOPEN_UID_SIZE];

	if (!is_uid_field(field)) {
		return store_original(entry, subindex, field, value);
	}
	if (value->type != field->type) {
		return ODR_TYPE_MISMATCH;
	}
	if (!encode_uid(value->as.string, wire)) {
		adapter->rejected_uids++;
	}
	return OD_set_value(entry, subindex, wire, sizeof(wire), true);
}

static ODR_t load_original(OD_entry_t *entry, uint8_t subindex,
			   const hq_entity_field_desc_t *field,
			   char *string_destination, size_t string_capacity,
			   hq_entity_value_t *value)
{
	OD_IO_t io;
	ODR_t result = OD_getSub(entry, subindex, &io, true);

	if (result != ODR_OK) {
		return result;
	}
	return decode_value(&io.stream, field, string_destination,
			    string_capacity, value);
}

static ODR_t sync_parameter(hq_entity_canopen_parameter_binding_t *binding)
{
	hq_entity_value_t value;
	const char *entity_id = binding->entity != NULL ? binding->entity->id : NULL;
	hq_entity_status_t status = hq_entity_param_get(
		binding->adapter->dev, entity_id, binding->field->id, &value);

	if (status != HQ_ENTITY_OK) {
		return ODR_IDX_NOT_EXIST;
	}
	return store_original(binding->entry, 1u, binding->field, &value);
}

static ODR_t sync_flag(OD_entry_t *entry, bool value)
{
	hq_entity_field_desc_t field = { .id = "flag",
					 .type = HQ_ENTITY_VALUE_BOOL };
	hq_entity_value_t typed = { .id = "flag",
				    .type = HQ_ENTITY_VALUE_BOOL,
				    .as.boolean = value };

	return store_original(entry, 1u, &field, &typed);
}

static ODR_t entity_status_to_odr(hq_entity_status_t status)
{
	switch (status) {
	case HQ_ENTITY_OK:
		return ODR_OK;
	case HQ_ENTITY_ERR_INVALID_ARGUMENT:
	case HQ_ENTITY_ERR_TYPE_MISMATCH:
		return ODR_TYPE_MISMATCH;
	case HQ_ENTITY_ERR_INSUFFICIENT_STORAGE:
		return ODR_NO_RESOURCE;
	case HQ_ENTITY_ERR_STORE:
		/* Not DATA_TRANSF: a master reads that as an invalid parameter. */
		return ODR_HW;
	case HQ_ENTITY_ERR_NOT_INITIALIZED:
		return ODR_DATA_DEV_STATE;
	case HQ_ENTITY_ERR_INVALID_PARAM:
	case HQ_ENTITY_ERR_REJECTED:
	case HQ_ENTITY_ERR_NOT_FOUND:
	case HQ_ENTITY_ERR_UNKNOWN_COMMAND:
		return ODR_INVALID_VALUE;
	default:
		return ODR_GENERAL;
	}
}

static bool written_get(const hq_entity_canopen_command_binding_t *binding,
			size_t parameter_index)
{
	return (binding->written[parameter_index / 8u] &
		(uint8_t)(1u << (parameter_index % 8u))) != 0u;
}

static void written_set(hq_entity_canopen_command_binding_t *binding,
			size_t parameter_index)
{
	binding->written[parameter_index / 8u] |=
		(uint8_t)(1u << (parameter_index % 8u));
}

/*
 * A node that is not operational takes no command. The abort differs from the
 * one of the fail-safe latch so that a master can tell the two apart.
 */
static bool node_operational(const hq_entity_canopen_context_t *adapter)
{
	return adapter->co != NULL &&
	       CO_NMT_getInternalState(adapter->co->NMT) == CO_NMT_OPERATIONAL;
}

/* The next free queue slot, or NULL when the queue is full. */
static hq_entity_canopen_command_slot_t *
free_slot(hq_entity_canopen_context_t *adapter)
{
	return adapter->queue_count < adapter->queue_size ?
		       &adapter->slots[adapter->queue_head] : NULL;
}

static void commit_slot(hq_entity_canopen_context_t *adapter)
{
	adapter->queue_head = (adapter->queue_head + 1u) % adapter->queue_size;
	adapter->queue_count++;
}

static void clear_written(hq_entity_canopen_command_binding_t *binding)
{
	if (binding->command->param_count > 0u) {
		memset(binding->written, 0,
		       (binding->command->param_count + 7u) / 8u);
	}
}

static bool required_param_missing(
	const hq_entity_canopen_command_binding_t *binding)
{
	size_t index;

	for (index = 0; index < binding->command->param_count; index++) {
		if (binding->command->params[index].required &&
		    !written_get(binding, index)) {
			return true;
		}
	}
	return false;
}

/*
 * Abort of a command the entity runtime refuses. The dictionary types leave
 * only two ways to have invalid parameters: a required one that was not
 * written, or a value outside its range or enum.
 */
static ODR_t refusal_to_odr(const hq_entity_canopen_command_binding_t *binding,
			    hq_entity_status_t status)
{
	if (status == HQ_ENTITY_ERR_REJECTED) {
		return ODR_DATA_DEV_STATE; /* fail-safe latch */
	}
	if (status == HQ_ENTITY_ERR_INVALID_PARAM &&
	    !required_param_missing(binding)) {
		return ODR_INVALID_VALUE;
	}
	return ODR_DATA_TRANSF;
}

/* Decode the written parameters into @p slot and validate the command. */
static ODR_t load_command(hq_entity_canopen_command_binding_t *binding,
			  hq_entity_canopen_command_slot_t *slot)
{
	hq_entity_canopen_context_t *adapter = binding->adapter;
	hq_entity_command_result_t check = { 0 };
	hq_entity_status_t status;
	size_t index;

	slot->wire_name = binding->command->wire_name;
	slot->count = 0u;
	for (index = 0; index < binding->command->param_count; index++) {
		const hq_entity_field_desc_t *field = &binding->command->params[index];
		char *string_destination = NULL;
		size_t string_capacity = 0u;
		ODR_t result;

		if (!written_get(binding, index)) {
			continue;
		}
		if (field->type == HQ_ENTITY_VALUE_STRING) {
			string_destination = (char *)slot->strings +
				slot->count * adapter->max_command_string;
			string_capacity = adapter->max_command_string;
		}
		result = load_original(binding->entry, (uint8_t)(index + 2u),
				       field, string_destination, string_capacity,
				       &slot->values[slot->count]);
		if (result != ODR_OK) {
			return result;
		}
		slot->count++;
	}
	status = hq_entity_check_command(adapter->dev, slot->wire_name,
					 slot->values, slot->count, &check);
	return status == HQ_ENTITY_OK ? ODR_OK :
					refusal_to_odr(binding, status);
}

/*
 * The trigger write: only a valid command is queued. The written parameters
 * belong to this trigger, accepted or not; a full queue keeps them for a retry.
 */
static ODR_t queue_command(hq_entity_canopen_command_binding_t *binding)
{
	hq_entity_canopen_command_slot_t *slot = free_slot(binding->adapter);
	ODR_t result;

	if (slot == NULL) {
		return ODR_NO_RESOURCE;
	}
	result = load_command(binding, slot);
	if (result == ODR_OK) {
		commit_slot(binding->adapter);
	}
	clear_written(binding);
	return result;
}

static ODR_t command_write(OD_stream_t *stream, const void *buf,
			   OD_size_t count, OD_size_t *count_written)
{
	hq_entity_canopen_command_binding_t *binding = stream->object;
	ODR_t result;

	if (stream->subIndex == 0u) {
		return ODR_READONLY;
	}
	if (stream->subIndex > binding->command->param_count + 1u) {
		return ODR_SUB_NOT_EXIST;
	}
	if (!node_operational(binding->adapter)) {
		clear_written(binding);
		return ODR_DATA_LOC_CTRL;
	}
	result = OD_writeOriginal(stream, buf, count, count_written);
	if (result != ODR_OK && result != ODR_PARTIAL) {
		return result;
	}
	if (stream->subIndex == 1u) {
		return result == ODR_OK ? queue_command(binding) : result;
	}
	if (result == ODR_OK) {
		written_set(binding, stream->subIndex - 2u);
	}
	return result;
}

/* Any value triggers the device command reset; it runs in step. */
static ODR_t reset_write(OD_stream_t *stream, const void *buf, OD_size_t count,
			 OD_size_t *count_written)
{
	hq_entity_canopen_context_t *adapter = stream->object;
	hq_entity_canopen_command_slot_t *slot;
	ODR_t result;

	if (stream->subIndex == 0u) {
		return ODR_READONLY;
	}
	if (stream->subIndex != 1u) {
		return ODR_SUB_NOT_EXIST;
	}
	if (!node_operational(adapter)) {
		return ODR_DATA_LOC_CTRL;
	}
	slot = free_slot(adapter);
	if (slot == NULL) {
		return ODR_NO_RESOURCE;
	}
	result = OD_writeOriginal(stream, buf, count, count_written);
	if (result == ODR_OK) {
		slot->wire_name = "reset";
		slot->count = 0u;
		commit_slot(adapter);
	}
	return result;
}

static ODR_t parameter_read(OD_stream_t *stream, void *buf, OD_size_t count,
			    OD_size_t *count_read)
{
	hq_entity_canopen_parameter_binding_t *binding = stream->object;
	ODR_t result;

	if (stream->subIndex == 0u) {
		return OD_readOriginal(stream, buf, count, count_read);
	}
	result = sync_parameter(binding);
	if (result != ODR_OK) {
		return result;
	}
	return OD_readOriginal(stream, buf, count, count_read);
}

static ODR_t parameter_write(OD_stream_t *stream, const void *buf,
			     OD_size_t count, OD_size_t *count_written)
{
	hq_entity_canopen_parameter_binding_t *binding = stream->object;
	hq_entity_value_t value;
	hq_entity_status_t status;
	char *candidate = NULL;
	size_t candidate_capacity = 0u;
	const char *entity_id = binding->entity != NULL ? binding->entity->id : NULL;
	ODR_t result;

	if (stream->subIndex == 0u) {
		return ODR_READONLY;
	}
	if (stream->subIndex != 1u) {
		return ODR_SUB_NOT_EXIST;
	}
	result = OD_writeOriginal(stream, buf, count, count_written);
	if (result != ODR_OK) {
		return result;
	}
	if (binding->field->type == HQ_ENTITY_VALUE_STRING) {
		candidate = binding->string_data;
		candidate_capacity = binding->string_capacity;
	}
	result = load_original(binding->entry, 1u, binding->field, candidate,
			       candidate_capacity, &value);
	if (result == ODR_OK) {
		bool changed = false;

		/* A flash write here would outlast the SDO timeout of the
		 * master: hq_entity_canopen_step() saves. */
		status = hq_entity_param_apply(binding->adapter->dev, entity_id,
					       binding->field->id, &value,
					       &changed);
		if (status == HQ_ENTITY_OK) {
			if (changed || binding->save_failed) {
				binding->save_pending = true;
			}
			result = sync_parameter(binding);
			return result;
		}
		result = entity_status_to_odr(status);
	}
	(void)sync_parameter(binding);
	return result;
}

static ODR_t game_active_read(OD_stream_t *stream, void *buf, OD_size_t count,
			      OD_size_t *count_read)
{
	hq_entity_canopen_context_t *adapter = stream->object;
	ODR_t result;

	if (stream->subIndex == 0u) {
		return OD_readOriginal(stream, buf, count, count_read);
	}
	result = sync_flag(adapter->game_entry,
			   hq_entity_is_game_active(adapter->dev));
	if (result != ODR_OK) {
		return result;
	}
	return OD_readOriginal(stream, buf, count, count_read);
}

static ODR_t game_active_write(OD_stream_t *stream, const void *buf,
			       OD_size_t count, OD_size_t *count_written)
{
	hq_entity_canopen_context_t *adapter = stream->object;
	hq_entity_field_desc_t field = { .id = "game_active",
					 .type = HQ_ENTITY_VALUE_BOOL };
	hq_entity_value_t value;
	hq_entity_status_t status;
	ODR_t result;

	if (stream->subIndex == 0u) {
		return ODR_READONLY;
	}
	if (stream->subIndex != 1u) {
		return ODR_SUB_NOT_EXIST;
	}
	result = OD_writeOriginal(stream, buf, count, count_written);
	if (result != ODR_OK) {
		return result;
	}
	result = load_original(adapter->game_entry, 1u, &field, NULL, 0u, &value);
	if (result == ODR_OK) {
		status = hq_entity_set_game_active(adapter->dev, value.as.boolean);
		if (status == HQ_ENTITY_OK) {
			return sync_flag(adapter->game_entry, value.as.boolean);
		}
		result = entity_status_to_odr(status);
	}
	(void)sync_flag(adapter->game_entry,
			hq_entity_is_game_active(adapter->dev));
	return result;
}

static void request_tpdo(hq_entity_canopen_context_t *adapter,
			 size_t entity_index, bool uid)
{
	size_t number = tpdo_number(adapter->dev->desc, entity_index, uid);

	if (adapter->co != NULL) {
		CO_TPDOsendRequest(&adapter->co->TPDO[number - 1u]);
	}
}

/* The TPDO of the event FIFO follows those of the entities. */
static void request_fifo_tpdo(hq_entity_canopen_context_t *adapter)
{
	const hq_entity_device_desc_t *desc = adapter->dev->desc;
	size_t number = 0u;
	size_t index;

	for (index = 0; index < desc->entity_count; index++) {
		number += entity_tpdo_count(&desc->entities[index]);
	}
	if (adapter->co != NULL) {
		CO_TPDOsendRequest(&adapter->co->TPDO[number]);
	}
}

/* Show the oldest record, or an empty one, and the two counters. */
static ODR_t fifo_publish(hq_entity_canopen_context_t *adapter)
{
	static const hq_entity_canopen_event_t none = { 0 };
	const hq_entity_canopen_event_t *record =
		adapter->fifo_count > 0u ? &adapter->fifo[adapter->fifo_oldest] :
					   &none;
	OD_entry_t *entry = adapter->fifo_entry;
	uint16_t lost = adapter->events_lost > UINT16_MAX ?
				UINT16_MAX : (uint16_t)adapter->events_lost;
	bool ok;

	ok = OD_set_u32(entry, HQ_ENTITY_CANOPEN_FIFO_SEQ, record->seq, true) ==
		     ODR_OK &&
	     OD_set_u8(entry, HQ_ENTITY_CANOPEN_FIFO_ENTITY, record->entity,
		       true) == ODR_OK &&
	     OD_set_u8(entry, HQ_ENTITY_CANOPEN_FIFO_CODE, record->code, true) ==
		     ODR_OK &&
	     OD_set_u8(entry, HQ_ENTITY_CANOPEN_FIFO_LENGTH, record->length,
		       true) == ODR_OK &&
	     OD_set_value(entry, HQ_ENTITY_CANOPEN_FIFO_DATA,
			  (void *)record->data, sizeof(record->data),
			  true) == ODR_OK &&
	     OD_set_u32(entry, HQ_ENTITY_CANOPEN_FIFO_NEWEST, adapter->fifo_seq,
			true) == ODR_OK &&
	     OD_set_u16(entry, HQ_ENTITY_CANOPEN_FIFO_LOST, lost, true) == ODR_OK;
	return ok ? ODR_OK : ODR_DEV_INCOMPAT;
}

/*
 * A full FIFO drops the new event: the oldest record never changes while the
 * master reads it object by object.
 */
static void fifo_push(hq_entity_canopen_context_t *adapter,
		      hq_entity_canopen_event_t *event)
{
	if (adapter->fifo_count == CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO) {
		adapter->events_lost++;
	} else {
		/* Zero means "no record". */
		if (++adapter->fifo_seq == 0u) {
			adapter->fifo_seq = 1u;
		}
		event->seq = adapter->fifo_seq;
		adapter->fifo[(adapter->fifo_oldest + adapter->fifo_count) %
			      CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO] = *event;
		adapter->fifo_count++;
	}
	if (fifo_publish(adapter) != ODR_OK) {
		adapter->od_error = true;
		return;
	}
	request_fifo_tpdo(adapter);
}

/* Only the acknowledge object is written: any other seq than the oldest one is
 * ignored. */
static ODR_t fifo_write(OD_stream_t *stream, const void *buf, OD_size_t count,
			OD_size_t *count_written)
{
	hq_entity_canopen_context_t *adapter = stream->object;
	uint32_t seq;
	ODR_t result;

	if (stream->subIndex != HQ_ENTITY_CANOPEN_FIFO_ACK) {
		return ODR_READONLY;
	}
	result = OD_writeOriginal(stream, buf, count, count_written);
	if (result != ODR_OK) {
		return result;
	}
	seq = read_uint(stream->dataOrig, sizeof(seq));
	if (adapter->fifo_count == 0u ||
	    seq != adapter->fifo[adapter->fifo_oldest].seq) {
		return ODR_OK;
	}
	adapter->fifo_oldest = (adapter->fifo_oldest + 1u) %
			       CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO;
	adapter->fifo_count--;
	return fifo_publish(adapter);
}

/*
 * Tells the boots of a node apart, so that the event_id of the gateway does not
 * repeat. The uptime would: it restarts from zero.
 */
static uint32_t random_boot_id(void)
{
#ifdef ESP_PLATFORM
	return esp_random();
#else
	uint32_t value = 0u;

	if (getrandom(&value, sizeof(value), GRND_NONBLOCK) !=
	    (ssize_t)sizeof(value)) {
		value = (uint32_t)time(NULL);
	}
	return value;
#endif
}

static hq_entity_canopen_result_t bind_fifo(hq_entity_canopen_context_t *adapter)
{
	const hq_entity_device_desc_t *desc = adapter->dev->desc;
	size_t index;

	for (index = 0; index < desc->entity_count; index++) {
		if (desc->entities[index].event_count > 0u) {
			break;
		}
	}
	if (index == desc->entity_count) {
		return HQ_ENTITY_CANOPEN_OK;
	}
	adapter->fifo_entry = OD_find(OD, HQ_ENTITY_CANOPEN_FIFO_INDEX);
	if (adapter->fifo_entry == NULL) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	adapter->fifo_extension.object = adapter;
	adapter->fifo_extension.read = OD_readOriginal;
	adapter->fifo_extension.write = fifo_write;
	if (OD_set_u32(adapter->fifo_entry, HQ_ENTITY_CANOPEN_FIFO_BOOT_ID,
		       adapter->config.boot_id != 0u ? adapter->config.boot_id :
						       random_boot_id(),
		       true) != ODR_OK ||
	    OD_extension_init(adapter->fifo_entry, &adapter->fifo_extension) !=
		    ODR_OK ||
	    fifo_publish(adapter) != ODR_OK) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	return HQ_ENTITY_CANOPEN_OK;
}

static void state_changed(hq_entity_t *dev, const char *entity_id,
			  const char *field_id,
			  const hq_entity_value_t *value, void *user)
{
	hq_entity_canopen_context_t *adapter = user;
	const hq_entity_desc_t *entity;
	const hq_entity_field_desc_t *field = NULL;
	OD_entry_t *entry;
	size_t entity_index;
	size_t field_index;
	ODR_t result;

	(void)dev;
	if (!find_entity_index(adapter->dev, entity_id, &entity_index)) {
		adapter->od_error = true;
		return;
	}
	entity = &adapter->dev->desc->entities[entity_index];
	for (field_index = 0; field_index < entity->state_count; field_index++) {
		if (strcmp(entity->state[field_index].id, field_id) == 0) {
			field = &entity->state[field_index];
			break;
		}
	}
	if (field == NULL) {
		adapter->od_error = true;
		return;
	}
	entry = OD_find(OD, (uint16_t)(HQ_ENTITY_CANOPEN_STATE_BASE + entity_index));
	result = store_state(adapter, entry, (uint8_t)(field_index + 1u), field,
			     value);
	if (result != ODR_OK) {
		adapter->od_error = true;
		return;
	}
	request_tpdo(adapter, entity_index, is_uid_field(field));
}

static const hq_entity_event_desc_t *find_event_description(
	const hq_entity_desc_t *entity, const char *event_id)
{
	size_t index;

	for (index = 0; index < entity->event_description_count; index++) {
		if (strcmp(entity->event_descriptions[index].id, event_id) == 0) {
			return &entity->event_descriptions[index];
		}
	}
	return NULL;
}

/* data holds capacity bytes; length receives the number of bytes used. */
static ODR_t
encode_event_data(const hq_entity_desc_t *entity, const char *event_id,
		  const hq_entity_value_t *values, size_t count,
		  uint8_t data[HQ_ENTITY_CANOPEN_EVENT_RECORD_DATA_SIZE],
		  size_t capacity, size_t *length)
{
	const hq_entity_event_desc_t *description =
		find_event_description(entity, event_id);
	size_t offset = 0u;
	size_t index;

	memset(data, 0, HQ_ENTITY_CANOPEN_EVENT_RECORD_DATA_SIZE);
	if (description != NULL) {
		if (description->data_count != count) {
			return ODR_INVALID_VALUE;
		}
		for (index = 0; index < count; index++) {
			const hq_entity_field_desc_t *field = &description->data[index];
			size_t width = is_uid_field(field) ?
					       HQ_ENTITY_CANOPEN_UID_SIZE :
					       field_width(field, HQ_ENTITY_CANOPEN_EVENT_STRING_SIZE);
			ODR_t result;

			if (width == 0u || offset + width > capacity ||
			    values[index].type != field->type || values[index].id == NULL ||
			    field->id == NULL || strcmp(values[index].id, field->id) != 0) {
				return ODR_INVALID_VALUE;
			}
			if (is_uid_field(field)) {
				if (!encode_uid(values[index].as.string, data + offset)) {
					return ODR_DATA_LONG;
				}
				offset += width;
				continue;
			}
			result = encode_value(data + offset, capacity - offset,
					      field, &values[index],
					      HQ_ENTITY_CANOPEN_EVENT_STRING_SIZE, false);
			if (result != ODR_OK) {
				return result;
			}
			offset += width;
		}
		*length = offset;
		return ODR_OK;
	}
	for (index = 0; index < count; index++) {
		hq_entity_field_desc_t field = { .id = values[index].id,
						 .type = values[index].type };
		size_t width;
		ODR_t result;

		if (field.type == HQ_ENTITY_VALUE_ENUM) {
			return ODR_TYPE_MISMATCH;
		}
		width = field_width(&field, HQ_ENTITY_CANOPEN_EVENT_STRING_SIZE);
		if (width == 0u || offset + width > capacity) {
			return ODR_DATA_LONG;
		}
		result = encode_value(data + offset, capacity - offset,
				      &field, &values[index],
				      HQ_ENTITY_CANOPEN_EVENT_STRING_SIZE, false);
		if (result != ODR_OK) {
			return result;
		}
		offset += width;
	}
	*length = offset;
	return ODR_OK;
}

/* Whether the event carries a uid that the record cannot hold. */
static bool event_uid_refused(const hq_entity_desc_t *entity,
			      const char *event_id,
			      const hq_entity_value_t *values, size_t count)
{
	const hq_entity_event_desc_t *description =
		find_event_description(entity, event_id);
	uint8_t wire[HQ_ENTITY_CANOPEN_UID_SIZE];
	size_t index;

	if (description == NULL || description->data_count != count) {
		return false;
	}
	for (index = 0; index < count; index++) {
		if (is_uid_field(&description->data[index]) &&
		    values[index].type == HQ_ENTITY_VALUE_STRING &&
		    !encode_uid(values[index].as.string, wire)) {
			return true;
		}
	}
	return false;
}

static void entity_event(hq_entity_t *dev, const char *entity_id,
			 const char *event_id, const hq_entity_value_t *values,
			 size_t count, void *user)
{
	hq_entity_canopen_context_t *adapter = user;
	const hq_entity_desc_t *entity;
	uint8_t code = 0u;
	uint8_t data[HQ_ENTITY_CANOPEN_EVENT_RECORD_DATA_SIZE];
	size_t entity_index;
	size_t index;
	size_t length = 0u;
	ODR_t result;

	(void)dev;
	if (!find_entity_index(adapter->dev, entity_id, &entity_index)) {
		adapter->od_error = true;
		return;
	}
	entity = &adapter->dev->desc->entities[entity_index];
	for (index = 0; index < entity->event_count; index++) {
		if (strcmp(entity->events[index], event_id) == 0) {
			code = (uint8_t)(index + 1u);
			break;
		}
	}
	if (code == 0u) {
		adapter->od_error = true;
		return;
	}
	/* The presentation was counted when the state was stored. */
	if (event_uid_refused(entity, event_id, values, count)) {
		return;
	}
	result = encode_event_data(entity, event_id, values, count, data,
				   sizeof(data), &length);
	if (result != ODR_OK) {
		adapter->od_error = true;
		return;
	}
	{
		hq_entity_canopen_event_t record = {
			.entity = (uint8_t)entity_index,
			.code = code,
			.length = (uint8_t)length,
		};

		memcpy(record.data, data, sizeof(record.data));
		fifo_push(adapter, &record);
	}
}

static ODR_t bind_command(hq_entity_canopen_context_t *adapter,
			  hq_entity_canopen_command_binding_t *binding,
			  const hq_entity_command_desc_t *command, size_t index)
{
	size_t written_size = (command->param_count + 7u) / 8u;

	memset(binding, 0, sizeof(*binding));
	binding->adapter = adapter;
	binding->command = command;
	binding->entry = OD_find(OD, (uint16_t)(HQ_ENTITY_CANOPEN_COMMAND_BASE + index));
	if (binding->entry == NULL) {
		return ODR_IDX_NOT_EXIST;
	}
	if (written_size > 0u) {
		binding->written = calloc(written_size, 1u);
		if (binding->written == NULL) {
			return ODR_OUT_OF_MEM;
		}
	}
	binding->extension.object = binding;
	binding->extension.read = OD_readOriginal;
	binding->extension.write = command_write;
	return OD_extension_init(binding->entry, &binding->extension);
}

static ODR_t bind_parameter(hq_entity_canopen_context_t *adapter,
			    hq_entity_canopen_parameter_binding_t *binding,
			    const hq_entity_desc_t *entity,
			    const hq_entity_field_desc_t *field, size_t index)
{
	OD_IO_t io;
	ODR_t result;

	memset(binding, 0, sizeof(*binding));
	binding->adapter = adapter;
	binding->entity = entity;
	binding->field = field;
	binding->entry = OD_find(OD, (uint16_t)(HQ_ENTITY_CANOPEN_PARAMETER_BASE + index));
	if (binding->entry == NULL) {
		return ODR_IDX_NOT_EXIST;
	}
	if (field->type == HQ_ENTITY_VALUE_STRING) {
		result = OD_getSub(binding->entry, 1u, &io, true);
		if (result != ODR_OK) {
			return result;
		}
		binding->string_capacity = io.stream.dataLength + 1u;
		binding->string_data = calloc(binding->string_capacity, 1u);
		if (binding->string_data == NULL) {
			return ODR_OUT_OF_MEM;
		}
	}
	binding->extension.object = binding;
	binding->extension.read = parameter_read;
	binding->extension.write = parameter_write;
	result = OD_extension_init(binding->entry, &binding->extension);
	if (result != ODR_OK) {
		return result;
	}
	return sync_parameter(binding);
}

static int allocate_command_queue(hq_entity_canopen_context_t *adapter)
{
	size_t index;

	adapter->slots = calloc(adapter->queue_size, sizeof(*adapter->slots));
	if (adapter->slots == NULL) {
		return -1;
	}
	if (adapter->max_command_params > 0u && adapter->max_command_string > 0u &&
	    adapter->max_command_string > SIZE_MAX / adapter->max_command_params) {
		return -1;
	}
	for (index = 0; index < adapter->queue_size; index++) {
		hq_entity_canopen_command_slot_t *slot = &adapter->slots[index];

		if (adapter->max_command_params > 0u) {
			slot->values = calloc(adapter->max_command_params,
					      sizeof(*slot->values));
			if (slot->values == NULL) {
				return -1;
			}
		}
		if (adapter->max_command_params > 0u &&
		    adapter->max_command_string > 0u) {
			slot->strings = calloc(adapter->max_command_params,
					       adapter->max_command_string);
			if (slot->strings == NULL) {
				return -1;
			}
		}
	}
	return 0;
}

/* Save one parameter written over SDO. False when none is left. */
static bool save_next_parameter(hq_entity_canopen_context_t *adapter)
{
	size_t index;

	for (index = 0; index < adapter->parameter_count; index++) {
		hq_entity_canopen_parameter_binding_t *binding =
			&adapter->parameters[index];
		const char *entity_id;

		if (!binding->save_pending) {
			continue;
		}
		entity_id = binding->entity != NULL ? binding->entity->id : NULL;
		binding->save_pending = false;
		binding->save_failed =
			hq_entity_param_save(adapter->dev, entity_id,
					     binding->field->id) != HQ_ENTITY_OK;
		if (binding->save_failed) {
			adapter->param_save_failures++;
			osal_log_warning("[entity-canopen] parameter %s%s%s not "
					 "saved",
					 entity_id != NULL ? entity_id : "",
					 entity_id != NULL ? "." : "",
					 binding->field->id);
		}
		return true;
	}
	return false;
}

static void release(hq_entity_canopen_context_t *adapter)
{
	size_t index;

	if (adapter->parameters != NULL) {
		while (save_next_parameter(adapter)) {
		}
	}

	if (adapter->callbacks_registered && adapter->dev != NULL) {
		(void)hq_entity_on_state_change(adapter->dev, NULL, NULL);
		(void)hq_entity_on_event(adapter->dev, NULL, NULL);
	}
	if (adapter->co != NULL) {
		CO_delete(adapter->co);
		adapter->co = NULL;
	}
	if (adapter->game_entry != NULL) {
		(void)OD_extension_init(adapter->game_entry, NULL);
	}
	if (adapter->reset_entry != NULL) {
		(void)OD_extension_init(adapter->reset_entry, NULL);
	}
	if (adapter->fifo_entry != NULL) {
		(void)OD_extension_init(adapter->fifo_entry, NULL);
	}
	if (adapter->commands != NULL) {
		for (index = 0; index < adapter->command_count; index++) {
			hq_entity_canopen_command_binding_t *binding =
				&adapter->commands[index];

			if (binding->entry != NULL) {
				(void)OD_extension_init(binding->entry, NULL);
			}
			free(binding->written);
		}
	}
	if (adapter->parameters != NULL) {
		for (index = 0; index < adapter->parameter_count; index++) {
			hq_entity_canopen_parameter_binding_t *binding =
				&adapter->parameters[index];

			if (binding->entry != NULL) {
				(void)OD_extension_init(binding->entry, NULL);
			}
free(binding->string_data);
		}
	}
	if (adapter->slots != NULL) {
		for (index = 0; index < adapter->queue_size; index++) {
			free(adapter->slots[index].values);
			free(adapter->slots[index].strings);
		}
	}
	free(adapter->slots);
	free(adapter->commands);
	free(adapter->parameters);
	memset(adapter, 0, sizeof(*adapter));
}

static hq_entity_canopen_result_t initialize_bindings(
	hq_entity_canopen_context_t *adapter)
{
	const hq_entity_device_desc_t *desc = adapter->dev->desc;
	size_t command_index = 0u;
	size_t parameter_index = 0u;
	size_t index;
	ODR_t result = ODR_OK;

	adapter->command_count = count_commands(desc);
	adapter->parameter_count = count_parameters(desc);
	if (desc->entity_count > HQ_ENTITY_CANOPEN_MAX_MAPPED_ITEMS ||
	    adapter->command_count > HQ_ENTITY_CANOPEN_MAX_MAPPED_ITEMS ||
	    adapter->parameter_count > HQ_ENTITY_CANOPEN_MAX_MAPPED_ITEMS) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	if (adapter->command_count > 0u) {
		adapter->commands = calloc(adapter->command_count,
					   sizeof(*adapter->commands));
		if (adapter->commands == NULL) {
			return HQ_ENTITY_CANOPEN_ERR_NO_RESOURCE;
		}
	}
	if (adapter->parameter_count > 0u) {
		adapter->parameters = calloc(adapter->parameter_count,
					     sizeof(*adapter->parameters));
		if (adapter->parameters == NULL) {
			return HQ_ENTITY_CANOPEN_ERR_NO_RESOURCE;
		}
	}
	for (index = 0; index < desc->command_count; index++) {
		const hq_entity_command_desc_t *command = &desc->commands[index];

		if (is_implicit_command(command)) {
			continue;
		}
		result = bind_command(adapter, &adapter->commands[command_index],
				      command, command_index);
		command_index++;
		if (result != ODR_OK) {
			goto od_fail;
		}
	}
	for (index = 0; index < desc->entity_count; index++) {
		const hq_entity_desc_t *entity = &desc->entities[index];
		size_t command;

		for (command = 0; command < entity->command_count; command++) {
			result = bind_command(adapter, &adapter->commands[command_index],
					      &entity->commands[command], command_index);
			command_index++;
			if (result != ODR_OK) {
				goto od_fail;
			}
		}
	}
	for (index = 0; index < desc->parameter_count; index++) {
		result = bind_parameter(adapter, &adapter->parameters[parameter_index],
					NULL, &desc->parameters[index], parameter_index);
		parameter_index++;
		if (result != ODR_OK) {
			goto od_fail;
		}
	}
	for (index = 0; index < desc->entity_count; index++) {
		const hq_entity_desc_t *entity = &desc->entities[index];
		size_t parameter;

		for (parameter = 0; parameter < entity->parameter_count; parameter++) {
			result = bind_parameter(adapter,
						&adapter->parameters[parameter_index], entity,
						&entity->parameters[parameter], parameter_index);
			parameter_index++;
			if (result != ODR_OK) {
				goto od_fail;
			}
		}
	}
	for (index = 0; index < adapter->command_count; index++) {
		const hq_entity_command_desc_t *command = adapter->commands[index].command;
		size_t parameter;

		if (command->param_count > adapter->max_command_params) {
			adapter->max_command_params = command->param_count;
		}
		for (parameter = 0; parameter < command->param_count; parameter++) {
			if (command->params[parameter].type == HQ_ENTITY_VALUE_STRING) {
				OD_IO_t io;

				result = OD_getSub(adapter->commands[index].entry,
						   (uint8_t)(parameter + 2u), &io, true);
				if (result != ODR_OK) {
					goto od_fail;
				}
				if (io.stream.dataLength + 1u > adapter->max_command_string) {
					adapter->max_command_string = io.stream.dataLength + 1u;
				}
			}
		}
	}
	return HQ_ENTITY_CANOPEN_OK;

od_fail:
	return result == ODR_OUT_OF_MEM ? HQ_ENTITY_CANOPEN_ERR_NO_RESOURCE :
					   HQ_ENTITY_CANOPEN_ERR_OD;
}

static hq_entity_canopen_result_t synchronize_od(
	hq_entity_canopen_context_t *adapter)
{
	const hq_entity_device_desc_t *desc = adapter->dev->desc;
	OD_entry_t *identity = OD_find(OD, HQ_ENTITY_CANOPEN_IDENTITY_INDEX);
	OD_entry_t *failsafe = OD_find(OD, HQ_ENTITY_CANOPEN_FAILSAFE_INDEX);
	size_t entity_index;
	ODR_t result;

	if (identity == NULL || failsafe == NULL || adapter->game_entry == NULL) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	if (OD_set_u32(identity, 1u, adapter->config.vendor_id, true) != ODR_OK ||
	    OD_set_u32(identity, 2u, adapter->config.product_code, true) != ODR_OK ||
	    OD_set_u32(identity, 3u, adapter->config.contract_rev, true) != ODR_OK ||
	    OD_set_u32(identity, 4u, adapter->config.serial_number, true) != ODR_OK) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];
		size_t field_index;

		if (entity->event_description_count > 0u &&
		    entity->event_description_count != entity->event_count) {
			return HQ_ENTITY_CANOPEN_ERR_OD;
		}
		for (field_index = 0; field_index < entity->state_count; field_index++) {
			const hq_entity_field_desc_t *field = &entity->state[field_index];
			hq_entity_value_t value;
			OD_entry_t *entry = OD_find(
				OD, (uint16_t)(HQ_ENTITY_CANOPEN_STATE_BASE + entity_index));

			if (hq_entity_get_state(adapter->dev, entity->id, field->id, &value) !=
			    HQ_ENTITY_OK) {
				return HQ_ENTITY_CANOPEN_ERR_OD;
			}
			result = store_state(adapter, entry,
					     (uint8_t)(field_index + 1u), field,
					     &value);
			if (result != ODR_OK) {
				return HQ_ENTITY_CANOPEN_ERR_OD;
			}
		}
		if (entity_tpdo_count(entity) > 0u) {
			size_t number = tpdo_number(desc, entity_index, true);

			if (OD_find(OD, (uint16_t)(HQ_ENTITY_CANOPEN_TPDO_COMMUNICATION_BASE +
						  number - 1u)) == NULL ||
			    OD_find(OD, (uint16_t)(HQ_ENTITY_CANOPEN_TPDO_MAPPING_BASE +
						  number - 1u)) == NULL) {
				return HQ_ENTITY_CANOPEN_ERR_OD;
			}
		}
	}
	result = sync_flag(adapter->game_entry,
			   hq_entity_is_game_active(adapter->dev));
	if (result != ODR_OK) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	result = sync_flag(failsafe, hq_entity_is_failsafe(adapter->dev));
	return result == ODR_OK ? HQ_ENTITY_CANOPEN_OK : HQ_ENTITY_CANOPEN_ERR_OD;
}

/*
 * The generated dictionary holds TPDO COB-ID bases and the default SDO server
 * node ID. Apply the run-time node ID: write base + node ID into every TPDO
 * communication object and the node ID into the SDO client entry. CANopenNode
 * adds the node ID by itself only to the predefined TPDO1..4 identifiers, so
 * the extra TPDOs need this too. The base is recovered from the stored value,
 * which keeps the operation repeatable across restarts with other node IDs.
 */
static hq_entity_canopen_result_t apply_node_id(uint8_t node_id)
{
	OD_entry_t *client = OD_find(OD, HQ_ENTITY_CANOPEN_SDO_CLIENT_INDEX);
	uint16_t index;

	if (client == NULL ||
	    OD_set_u8(client, HQ_ENTITY_CANOPEN_SDO_CLIENT_NODE_ID_SUBINDEX,
		      node_id, true) != ODR_OK) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	for (index = HQ_ENTITY_CANOPEN_TPDO_COMMUNICATION_BASE;
	     index < HQ_ENTITY_CANOPEN_TPDO_MAPPING_BASE; index++) {
		OD_entry_t *entry = OD_find(OD, index);
		uint32_t cob_id = 0u;

		if (entry == NULL) {
			break;
		}
		if (OD_get_u32(entry, 1u, &cob_id, true) != ODR_OK) {
			return HQ_ENTITY_CANOPEN_ERR_OD;
		}
		if ((cob_id & 0x7FFu) == 0u) {
			continue; /* unused identifier: nothing to offset */
		}
		cob_id = (cob_id & ~0x7Fu) + node_id;
		if (OD_set_u32(entry, 1u, cob_id, true) != ODR_OK) {
			return HQ_ENTITY_CANOPEN_ERR_OD;
		}
	}
	return HQ_ENTITY_CANOPEN_OK;
}

hq_entity_canopen_result_t hq_entity_canopen_start(
	hq_entity_t *dev, const hq_entity_canopen_config_t *config)
{
	hq_entity_canopen_context_t *adapter = &s_adapter;
	hq_entity_canopen_result_t result;
	uint32_t error_info = 0u;
	CO_ReturnError_t canopen_result;

	if (dev == NULL || config == NULL || config->can == NULL ||
	    config->node_id == 0u || config->node_id > 127u ||
	    config->command_queue_size > HQ_ENTITY_CANOPEN_MAX_COMMAND_QUEUE_SIZE) {
		return HQ_ENTITY_CANOPEN_ERR_INVALID_ARGUMENT;
	}
	if (!dev->initialized || dev->desc == NULL) {
		return HQ_ENTITY_CANOPEN_ERR_NOT_INITIALIZED;
	}
	if (OD == NULL) {
		return HQ_ENTITY_CANOPEN_ERR_OD;
	}
	if (adapter->started) {
		return HQ_ENTITY_CANOPEN_ERR_ALREADY_INITIALIZED;
	}
	result = apply_node_id(config->node_id);
	if (result != HQ_ENTITY_CANOPEN_OK) {
		return result;
	}
	memset(adapter, 0, sizeof(*adapter));
	adapter->dev = dev;
	adapter->config = *config;
	adapter->queue_size = config->command_queue_size != 0u ?
				      config->command_queue_size :
				      HQ_ENTITY_CANOPEN_DEFAULT_COMMAND_QUEUE_SIZE;
	adapter->game_entry = OD_find(OD, HQ_ENTITY_CANOPEN_GAME_ACTIVE_INDEX);
	if (adapter->game_entry == NULL) {
		result = HQ_ENTITY_CANOPEN_ERR_OD;
		goto fail;
	}
	adapter->game_extension.object = adapter;
	adapter->game_extension.read = game_active_read;
	adapter->game_extension.write = game_active_write;
	if (OD_extension_init(adapter->game_entry, &adapter->game_extension) != ODR_OK) {
		result = HQ_ENTITY_CANOPEN_ERR_OD;
		goto fail;
	}
	adapter->reset_entry = OD_find(OD, HQ_ENTITY_CANOPEN_RESET_INDEX);
	if (adapter->reset_entry == NULL) {
		result = HQ_ENTITY_CANOPEN_ERR_OD;
		goto fail;
	}
	adapter->reset_extension.object = adapter;
	adapter->reset_extension.read = OD_readOriginal;
	adapter->reset_extension.write = reset_write;
	if (OD_extension_init(adapter->reset_entry, &adapter->reset_extension) !=
	    ODR_OK) {
		result = HQ_ENTITY_CANOPEN_ERR_OD;
		goto fail;
	}
	result = initialize_bindings(adapter);
	if (result != HQ_ENTITY_CANOPEN_OK) {
		goto fail;
	}
	result = bind_fifo(adapter);
	if (result != HQ_ENTITY_CANOPEN_OK) {
		goto fail;
	}
	if (allocate_command_queue(adapter) != 0) {
		result = HQ_ENTITY_CANOPEN_ERR_NO_RESOURCE;
		goto fail;
	}
	result = synchronize_od(adapter);
	if (result != HQ_ENTITY_CANOPEN_OK) {
		goto fail;
	}
	adapter->co = CO_new(NULL, NULL);
	if (adapter->co == NULL) {
		result = HQ_ENTITY_CANOPEN_ERR_NO_RESOURCE;
		goto fail;
	}
	canopen_result = CO_CANinit(adapter->co, config->can, 0u);
	if (canopen_result == CO_ERROR_NO) {
		canopen_result = CO_CANopenInit(
			adapter->co, NULL, NULL, OD, NULL, 0u, 500u, 1000u, 1000u,
			false, config->node_id, &error_info);
	}
	if (canopen_result == CO_ERROR_NO) {
		canopen_result = CO_CANopenInitPDO(adapter->co, adapter->co->em, OD,
						   config->node_id, &error_info);
	}
	if (canopen_result != CO_ERROR_NO) {
		result = HQ_ENTITY_CANOPEN_ERR_CANOPEN;
		goto fail;
	}
	CO_CANsetNormalMode(adapter->co->CANmodule);
	if (hq_entity_on_state_change(dev, state_changed, adapter) != HQ_ENTITY_OK) {
		result = HQ_ENTITY_CANOPEN_ERR_INVALID_ARGUMENT;
		goto fail;
	}
	adapter->callbacks_registered = true;
	if (hq_entity_on_event(dev, entity_event, adapter) != HQ_ENTITY_OK) {
		result = HQ_ENTITY_CANOPEN_ERR_INVALID_ARGUMENT;
		goto fail;
	}
	adapter->started = true;
	return HQ_ENTITY_CANOPEN_OK;

fail:
	release(adapter);
	return result;
}

hq_entity_canopen_result_t hq_entity_canopen_step(hq_entity_t *dev,
						  uint32_t now_ms)
{
	hq_entity_canopen_context_t *adapter = &s_adapter;
	hq_entity_canopen_result_t result = HQ_ENTITY_CANOPEN_OK;
	uint32_t elapsed_us;
	bool_t syncWas;
	OD_entry_t *failsafe;
	ODR_t od_result;

	if (dev == NULL || !adapter->started || adapter->dev != dev) {
		return HQ_ENTITY_CANOPEN_ERR_INVALID_ARGUMENT;
	}
	elapsed_us = adapter->stepped ?
			     (uint32_t)(now_ms - adapter->last_step_ms) * 1000u : 0u;
	adapter->last_step_ms = now_ms;
	adapter->stepped = true;
	failsafe = OD_find(OD, HQ_ENTITY_CANOPEN_FAILSAFE_INDEX);
	od_result = sync_flag(adapter->game_entry, hq_entity_is_game_active(dev));
	if (od_result == ODR_OK) {
		od_result = sync_flag(failsafe, hq_entity_is_failsafe(dev));
	}
	if (od_result != ODR_OK) {
		keep_first_error(&result, HQ_ENTITY_CANOPEN_ERR_OD);
	}
	(void)CO_process(adapter->co, false, elapsed_us, NULL);
	syncWas = CO_process_SYNC(adapter->co, elapsed_us, NULL);
	CO_process_RPDO(adapter->co, syncWas, elapsed_us, NULL);
	while (adapter->queue_count > 0u) {
		hq_entity_canopen_command_slot_t *slot =
			&adapter->slots[adapter->queue_tail];
		hq_entity_command_result_t command_result = { 0 };
		hq_entity_status_t status = hq_entity_dispatch(
			dev, slot->wire_name, slot->values, slot->count,
			&command_result);

		adapter->queue_tail = (adapter->queue_tail + 1u) % adapter->queue_size;
		adapter->queue_count--;
		if (status != HQ_ENTITY_OK) {
			keep_first_error(&result, HQ_ENTITY_CANOPEN_ERR_COMMAND);
		}
	}
	od_result = sync_flag(adapter->game_entry, hq_entity_is_game_active(dev));
	if (od_result == ODR_OK) {
		od_result = sync_flag(failsafe, hq_entity_is_failsafe(dev));
	}
	if (od_result != ODR_OK) {
		keep_first_error(&result, HQ_ENTITY_CANOPEN_ERR_OD);
	}
	CO_process_TPDO(adapter->co, syncWas, elapsed_us, NULL);
	/* One a step: the stack answers between two writes of the flash. */
	(void)save_next_parameter(adapter);
	if (adapter->od_error) {
		keep_first_error(&result, HQ_ENTITY_CANOPEN_ERR_OD);
		adapter->od_error = false;
	}
	return result;
}

uint32_t hq_entity_canopen_rejected_uids(const hq_entity_t *dev)
{
	return s_adapter.started && s_adapter.dev == dev ?
		       s_adapter.rejected_uids : 0u;
}

uint32_t hq_entity_canopen_param_save_failures(const hq_entity_t *dev)
{
	return s_adapter.started && s_adapter.dev == dev ?
		       s_adapter.param_save_failures : 0u;
}

uint32_t hq_entity_canopen_events_lost(const hq_entity_t *dev)
{
	return s_adapter.started && s_adapter.dev == dev ?
		       s_adapter.events_lost : 0u;
}

void hq_entity_canopen_stop(hq_entity_t *dev)
{
	if (!s_adapter.started || s_adapter.dev != dev) {
		return;
	}
	release(&s_adapter);
}
