#include "er_gateway_command.h"

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "osal_log.h"

#define ER_GATEWAY_COMMAND_PAYLOAD_MAX 1536u
#define ER_GATEWAY_CONFIGURE_WIRE_MAX 160u
#define ER_GATEWAY_GAME_ACTIVE_INDEX 0x2001u
/* Back-off of a failed write of the game state to a node. */
#define ER_GATEWAY_GAME_RETRY_MIN_MS 100u
#define ER_GATEWAY_GAME_RETRY_MAX_MS 5000u

typedef char er_gateway_command_float_is_32_bit[sizeof(float) == 4u ? 1 : -1];

static const hq_can_gateway_device_t *node_device(const er_gateway_node_t *node)
{
	return (const hq_can_gateway_device_t *)atomic_load_explicit(
		&node->child_device, memory_order_acquire);
}

/* Held for short sections only: no I/O, no calls into other components. */
static void lock_commands(er_gateway_t *gw)
{
	(void)osal_mutex_take(gw->command_mutex);
}

static void unlock_commands(er_gateway_t *gw)
{
	(void)osal_mutex_give(gw->command_mutex);
}

static bool game_node(const er_gateway_node_t *node)
{
	return atomic_load_explicit(&node->child_command_ready,
				    memory_order_acquire) &&
	       node->ident_state == ER_GATEWAY_IDENT_READY;
}

static void game_write_failed(er_gateway_t *gw, er_gateway_node_t *node,
			      uint32_t abort_code)
{
	if (!node->game_sync_failed) {
		node->game_sync_failed = true;
		node->child_state_dirty = true;
		osal_log_warning("[er-gateway] CAN node %u: game state not "
				 "written (abort 0x%08" PRIx32 "), retrying",
				 (unsigned)node->node_id, abort_code);
	}
	if (abort_code == (uint32_t)CO_SDO_AB_DATA_LOC_CTRL) {
		/* Not NMT operational: its heartbeat tells when it is. */
		node->game_wait_operational = true;
		return;
	}
	if (node->game_backoff_ms == 0u) {
		node->game_backoff_ms = ER_GATEWAY_GAME_RETRY_MIN_MS;
	} else if (node->game_backoff_ms < ER_GATEWAY_GAME_RETRY_MAX_MS / 2u) {
		node->game_backoff_ms *= 2u;
	} else {
		node->game_backoff_ms = ER_GATEWAY_GAME_RETRY_MAX_MS;
	}
	node->game_retry_wait = true;
	node->game_retry_ms = gw->last_sdo_step_ms;
}

/*
 * Write the game state to a node that has not acknowledged it. It is not a
 * queued command: the queue is served between two attempts. True while the
 * write holds, or waits for, the SDO client.
 */
static bool game_write_step(er_gateway_t *gw, er_gateway_node_t *node,
			    uint32_t elapsed_us, bool online)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
	CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
	CO_SDO_return_t result;
	bool started = false;

	if (!game_node(node)) {
		return false;
	}
	if (atomic_exchange(&node->game_retry_now, false)) {
		node->game_wait_operational = false;
		node->game_retry_wait = false;
		node->game_backoff_ms = 0u;
	}
	if (!node->game_sdo_active) {
		uint8_t value;

		if (!atomic_load(&node->game_command_pending) || !online ||
		    node->game_wait_operational || node->child_command_active ||
		    (node->game_retry_wait &&
		     (int32_t)(gw->last_sdo_step_ms - node->game_retry_ms) <
			     (int32_t)node->game_backoff_ms)) {
			return false;
		}
		if (node->child_initial_sdo_active || node->child_fifo.sdo_active) {
			return true;
		}
		lock_commands(gw);
		node->game_sdo_value = gw->game_active;
		unlock_commands(gw);
		value = node->game_sdo_value ? 1u : 0u;
		node->game_retry_wait = false;
		CO_SDOclientClose(client);
		if (CO_SDOclientDownloadInitiate(
			    client, ER_GATEWAY_GAME_ACTIVE_INDEX, 1u,
			    sizeof(value), gw->config.sdo_timeout_ms, false) !=
		    CO_SDO_RT_ok_communicationEnd) {
			game_write_failed(gw, node,
					  (uint32_t)CO_SDO_AB_NO_RESOURCE);
			return false;
		}
		(void)CO_SDOclientDownloadBufWrite(client, &value, sizeof(value));
		node->game_sdo_active = true;
		started = true;
	}
	result = CO_SDOclientDownload(client, started ? 0u : elapsed_us, false,
				      false, &abort_code, NULL, NULL);
	if (result > 0) {
		return true;
	}
	CO_SDOclientClose(client);
	node->game_sdo_active = false;
	if (result < 0) {
		game_write_failed(gw, node, (uint32_t)abort_code);
		return false;
	}
	lock_commands(gw);
	/* Changed while the write was on its way: written again. */
	if (node->game_sdo_value == gw->game_active) {
		atomic_store(&node->game_command_pending, false);
	}
	unlock_commands(gw);
	if (node->game_sync_failed) {
		node->game_sync_failed = false;
		node->child_state_dirty = true;
	}
	node->game_backoff_ms = 0u;
	return false;
}

void er_gateway_command_resync(er_gateway_t *gw, er_gateway_node_t *node)
{
	lock_commands(gw);
	atomic_store(&node->game_command_pending, gw->game_active_valid);
	unlock_commands(gw);
	atomic_store(&node->game_retry_now, true);
}

static hq_entity_status_t on_device_command(
	hq_entity_t *dev, const hq_entity_desc_t *entity,
	const hq_entity_command_desc_t *command, const hq_entity_value_t *params,
	size_t count, hq_entity_command_result_t *result, void *user)
{
	er_gateway_t *gw = user;
	bool active;
	unsigned int id;

	(void)result;
	if (gw == NULL || entity != NULL || command == NULL ||
	    command->wire_name == NULL || strcmp(command->wire_name, "game") != 0 ||
	    count != 1u || params == NULL || params[0].id == NULL ||
	    strcmp(params[0].id, "active") != 0 ||
	    params[0].type != HQ_ENTITY_VALUE_BOOL) {
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
	active = params[0].as.boolean;
	/* Accepted here; er_gateway_step() brings every node to this state. */
	lock_commands(gw);
	gw->game_active = active;
	gw->game_active_valid = true;
	for (id = 0u; id < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; id++) {
		atomic_store(&gw->nodes[id].game_command_pending, true);
		atomic_store(&gw->nodes[id].game_retry_now, true);
	}
	unlock_commands(gw);
	return hq_entity_set_game_active(dev, active);
}

hq_entity_status_t er_gateway_command_attach_entity(er_gateway_t *gw)
{
	if (gw == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (gw->config.entity_device == NULL) {
		return HQ_ENTITY_OK;
	}
	return hq_entity_register_handler(gw->config.entity_device, NULL,
					  on_device_command, gw);
}

void er_gateway_command_detach_entity(er_gateway_t *gw)
{
	if (gw != NULL && gw->config.entity_device != NULL) {
		(void)hq_entity_register_handler(gw->config.entity_device, NULL, NULL, NULL);
	}
}

static hq_integration_command_result_t
immediate_result(char *response_json, size_t response_size, const char *code)
{
	if (response_json != NULL && response_size > 0u) {
		(void)snprintf(response_json, response_size, "{\"code\":\"%s\"}", code);
	}
	return HQ_INTEGRATION_COMMAND_REJECTED;
}

static bool command_pending(const er_gateway_node_t *node)
{
	unsigned int head = atomic_load_explicit(&node->child_command_head,
						 memory_order_acquire);
	unsigned int tail = atomic_load_explicit(&node->child_command_tail,
						 memory_order_relaxed);

	return node->child_command_active || head != tail;
}

/* The result codes of an aborted SDO transfer (docs/CONTRACTS.md). */
static const char *abort_result_code(uint32_t abort_code)
{
	switch (abort_code) {
	case CO_SDO_AB_TIMEOUT:
		return "timeout";
	case CO_SDO_AB_DATA_DEV_STATE:
		return "failsafe";
	case CO_SDO_AB_INVALID_VALUE:
	case CO_SDO_AB_DATA_TRANSF:
		return "invalid_param";
	default:
		return "sdo_abort";
	}
}

/* Response of a command that ended with @p abort_code; NONE is success. */
static void format_abort_response(char *response, size_t size,
				  uint32_t abort_code)
{
	if (abort_code == CO_SDO_AB_NONE) {
		(void)snprintf(response, size, "{\"code\":\"ok\"}");
		return;
	}
	(void)snprintf(response, size,
		       "{\"code\":\"%s\",\"abort\":\"0x%08" PRIx32 "\"}",
		       abort_result_code(abort_code), abort_code);
}

static void finish_command(er_gateway_node_t *node,
			   er_gateway_command_slot_t *slot, const char *text_code,
			   uint32_t abort_code)
{
	char response[64];
	hq_integration_command_result_t outcome = HQ_INTEGRATION_COMMAND_REJECTED;
	unsigned int tail;

	if (text_code != NULL) {
		(void)snprintf(response, sizeof(response), "{\"code\":\"%s\"}",
			       text_code);
	} else {
		format_abort_response(response, sizeof(response), abort_code);
		if (abort_code == CO_SDO_AB_NONE) {
			outcome = HQ_INTEGRATION_COMMAND_ACCEPTED;
		}
	}
	if (slot->defer_token != NULL) {
		(void)hq_integration_publish_deferred_result(slot->defer_token, outcome,
							     response);
	}
	cJSON_Delete(slot->json);
	free(slot->payload_json);
	tail = atomic_load_explicit(&node->child_command_tail,
				    memory_order_relaxed);
	memset(slot, 0, sizeof(*slot));
	node->child_command_active = false;
	atomic_store_explicit(&node->child_command_tail, tail + 1u,
			      memory_order_release);
}

static void finish_text(er_gateway_node_t *node,
			er_gateway_command_slot_t *slot, const char *code)
{
	finish_command(node, slot, code, CO_SDO_AB_NONE);
}

static void finish_abort(er_gateway_node_t *node,
			 er_gateway_command_slot_t *slot, uint32_t abort_code)
{
	finish_command(node, slot, NULL, abort_code);
}

static const hq_can_gateway_field_t *
find_field(const hq_can_gateway_command_t *command, const char *name)
{
	size_t index;

	for (index = 0u; index < command->param_count; index++) {
		if (command->params[index].name != NULL &&
		    strcmp(command->params[index].name, name) == 0) {
			return &command->params[index];
		}
	}
	return NULL;
}

static const hq_can_gateway_command_t *
find_command(const hq_can_gateway_device_t *device, const char *wire_name)
{
	size_t index;

	for (index = 0u; index < device->command_count; index++) {
		if (device->commands[index].wire_name != NULL &&
		    strcmp(device->commands[index].wire_name, wire_name) == 0) {
			return &device->commands[index];
		}
	}
	return NULL;
}

static const hq_can_gateway_parameter_t *
find_parameter(const hq_can_gateway_device_t *device, const char *wire_name)
{
	size_t index;

	for (index = 0u; index < device->parameter_count; index++) {
		if (device->parameters[index].wire_name != NULL &&
		    strcmp(device->parameters[index].wire_name, wire_name) == 0) {
			return &device->parameters[index];
		}
	}
	return NULL;
}

static bool configure_parts(cJSON *root, const cJSON **entity,
			    const cJSON **id, const cJSON **value)
{
	const cJSON *item;

	*entity = NULL;
	*id = NULL;
	*value = NULL;
	if (!cJSON_IsObject(root)) {
		return false;
	}
	for (item = root->child; item != NULL; item = item->next) {
		const cJSON **destination;

		if (item->string == NULL || !cJSON_IsString(item) ||
		    item->valuestring == NULL) {
			return false;
		}
		if (strcmp(item->string, "entity") == 0) {
			destination = entity;
		} else if (strcmp(item->string, "id") == 0) {
			destination = id;
		} else if (strcmp(item->string, "value") == 0) {
			destination = value;
		} else {
			return false;
		}
		if (*destination != NULL) {
			return false;
		}
		*destination = item;
	}
	return *id != NULL && *value != NULL;
}

static bool configure_wire(const cJSON *entity, const cJSON *id, char *output,
			   size_t capacity)
{
	int written;

	if (entity == NULL || entity->valuestring[0] == '\0') {
		written = snprintf(output, capacity, "%s", id->valuestring);
	} else {
		written = snprintf(output, capacity, "%s.%s", entity->valuestring,
				   id->valuestring);
	}
	return written >= 0 && (size_t)written < capacity;
}

static bool enum_index(const hq_can_gateway_field_t *field, const char *text,
		       uint32_t *value)
{
	size_t index;

	for (index = 0u; index < field->enum_value_count; index++) {
		if (field->enum_values[index] != NULL &&
		    strcmp(field->enum_values[index], text) == 0) {
			*value = (uint32_t)index;
			return true;
		}
	}
	return false;
}

static bool valid_field_shape(const hq_can_gateway_field_t *field)
{
	if (field->name == NULL || field->subindex == 0u || field->size == 0u) {
		return false;
	}
	switch (field->type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		return field->size == 1u;
	case HQ_CAN_GATEWAY_VALUE_UINT:
	case HQ_CAN_GATEWAY_VALUE_INT:
	case HQ_CAN_GATEWAY_VALUE_FLOAT:
		return field->size == 4u;
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		return (field->size == 1u || field->size == 2u || field->size == 4u) &&
		       field->enum_values != NULL && field->enum_value_count > 0u;
	case HQ_CAN_GATEWAY_VALUE_STRING:
		return true;
	default:
		return false;
	}
}

static bool validate_native(const hq_can_gateway_field_t *field,
			    const cJSON *item)
{
	double number;
	uint32_t enum_value;

	if (!valid_field_shape(field)) {
		return false;
	}
	switch (field->type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		return cJSON_IsBool(item);
	case HQ_CAN_GATEWAY_VALUE_UINT:
	case HQ_CAN_GATEWAY_VALUE_INT:
	case HQ_CAN_GATEWAY_VALUE_FLOAT:
		if (!cJSON_IsNumber(item)) {
			return false;
		}
		number = item->valuedouble;
		if (!isfinite(number)) {
			return false;
		}
		if (field->type == HQ_CAN_GATEWAY_VALUE_FLOAT) {
			float converted;

			if (number > (double)FLT_MAX || number < -(double)FLT_MAX) {
				return false;
			}
			converted = (float)number;
			return isfinite(converted);
		}
		if (field->type == HQ_CAN_GATEWAY_VALUE_UINT) {
			uint32_t converted;

			if (number < 0.0 || number > (double)UINT32_MAX) {
				return false;
			}
			converted = (uint32_t)number;
			return (double)converted == number;
		} else {
			int32_t converted;

			if (number < (double)INT32_MIN || number > (double)INT32_MAX) {
				return false;
			}
			converted = (int32_t)number;
			return (double)converted == number;
		}
	case HQ_CAN_GATEWAY_VALUE_STRING:
		return cJSON_IsString(item) && item->valuestring != NULL &&
		       strlen(item->valuestring) < field->size;
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		return cJSON_IsString(item) && item->valuestring != NULL &&
		       enum_index(field, item->valuestring, &enum_value);
	default:
		return false;
	}
}

static bool validate_text(const hq_can_gateway_field_t *field, const char *text)
{
	char *end = NULL;
	uint32_t enum_value;

	if (!valid_field_shape(field) || text == NULL) {
		return false;
	}
	switch (field->type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		return strcmp(text, "true") == 0 || strcmp(text, "false") == 0 ||
		       strcmp(text, "1") == 0 || strcmp(text, "0") == 0;
	case HQ_CAN_GATEWAY_VALUE_UINT: {
		unsigned long parsed;

		if (text[0] == '\0' || text[0] == '-' ||
		    isspace((unsigned char)text[0])) {
			return false;
		}
		errno = 0;
		parsed = strtoul(text, &end, 10);
		return errno != ERANGE && end != text && *end == '\0' &&
		       parsed <= UINT32_MAX;
	}
	case HQ_CAN_GATEWAY_VALUE_INT: {
		long parsed;

		if (text[0] == '\0' || isspace((unsigned char)text[0])) {
			return false;
		}
		errno = 0;
		parsed = strtol(text, &end, 10);
		return errno != ERANGE && end != text && *end == '\0' &&
		       parsed >= INT32_MIN && parsed <= INT32_MAX;
	}
	case HQ_CAN_GATEWAY_VALUE_FLOAT: {
		float parsed;

		if (text[0] == '\0' || isspace((unsigned char)text[0])) {
			return false;
		}
		errno = 0;
		parsed = strtof(text, &end);
		return errno != ERANGE && end != text && *end == '\0' &&
		       isfinite(parsed);
	}
	case HQ_CAN_GATEWAY_VALUE_STRING:
		return strlen(text) <= field->size;
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		return enum_index(field, text, &enum_value);
	default:
		return false;
	}
}

static bool validate_root(er_gateway_command_slot_t *slot)
{
	cJSON *root = slot->json;
	const cJSON *item;

	if (slot->parameter != NULL) {
		const cJSON *entity;
		const cJSON *id;
		const cJSON *value;
		char wire[ER_GATEWAY_CONFIGURE_WIRE_MAX];

		return configure_parts(root, &entity, &id, &value) &&
		       configure_wire(entity, id, wire, sizeof(wire)) &&
		       strcmp(wire, slot->parameter->wire_name) == 0 &&
		       validate_text(&slot->parameter->field, value->valuestring);
	}
	if (!cJSON_IsObject(root) ||
	    (slot->command->param_count > 0u && slot->command->params == NULL)) {
		return false;
	}
	for (item = root->child; item != NULL; item = item->next) {
		const hq_can_gateway_field_t *field;
		const cJSON *previous;

		if (item->string == NULL) {
			return false;
		}
		field = find_field(slot->command, item->string);
		if (field == NULL || !validate_native(field, item)) {
			return false;
		}
		for (previous = root->child; previous != item; previous = previous->next) {
			if (previous->string != NULL &&
			    strcmp(previous->string, item->string) == 0) {
				return false;
			}
		}
	}
	for (size_t index = 0u; index < slot->command->param_count; index++) {
		const hq_can_gateway_field_t *field = &slot->command->params[index];

		if (field->required &&
		    cJSON_GetObjectItemCaseSensitive(root, field->name) == NULL) {
			return false;
		}
	}
	return true;
}

static void write_uint(uint8_t *destination, size_t width, uint32_t value)
{
	size_t index;

	for (index = 0u; index < width; index++) {
		destination[index] = (uint8_t)(value >> (index * 8u));
	}
}

static bool encode_native(er_gateway_command_slot_t *slot,
			  const hq_can_gateway_field_t *field, const cJSON *item)
{
	uint32_t value = 0u;

	memset(slot->scalar_data, 0, sizeof(slot->scalar_data));
	if (field->type == HQ_CAN_GATEWAY_VALUE_STRING) {
		slot->transfer_data = (const uint8_t *)item->valuestring;
		slot->transfer_size = strlen(item->valuestring) + 1u;
		return true;
	}
	switch (field->type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		value = cJSON_IsTrue(item) ? 1u : 0u;
		break;
	case HQ_CAN_GATEWAY_VALUE_UINT:
		value = (uint32_t)item->valuedouble;
		break;
	case HQ_CAN_GATEWAY_VALUE_INT:
		value = (uint32_t)(int32_t)item->valuedouble;
		break;
	case HQ_CAN_GATEWAY_VALUE_FLOAT: {
		float converted = (float)item->valuedouble;

		memcpy(&value, &converted, sizeof(value));
		break;
	}
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		if (!enum_index(field, item->valuestring, &value)) {
			return false;
		}
		break;
	default:
		return false;
	}
	write_uint(slot->scalar_data, field->size, value);
	slot->transfer_data = slot->scalar_data;
	slot->transfer_size = field->size;
	return true;
}

static bool encode_text(er_gateway_command_slot_t *slot,
			const hq_can_gateway_field_t *field, const char *text)
{
	uint32_t value = 0u;

	memset(slot->scalar_data, 0, sizeof(slot->scalar_data));
	if (field->type == HQ_CAN_GATEWAY_VALUE_STRING) {
		slot->transfer_data = (const uint8_t *)text;
		slot->transfer_size = strlen(text) + 1u;
		return true;
	}
	switch (field->type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		value = strcmp(text, "true") == 0 || strcmp(text, "1") == 0 ? 1u : 0u;
		break;
	case HQ_CAN_GATEWAY_VALUE_UINT:
		value = (uint32_t)strtoul(text, NULL, 10);
		break;
	case HQ_CAN_GATEWAY_VALUE_INT:
		value = (uint32_t)(int32_t)strtol(text, NULL, 10);
		break;
	case HQ_CAN_GATEWAY_VALUE_FLOAT: {
		float converted = strtof(text, NULL);

		memcpy(&value, &converted, sizeof(value));
		break;
	}
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		if (!enum_index(field, text, &value)) {
			return false;
		}
		break;
	default:
		return false;
	}
	write_uint(slot->scalar_data, field->size, value);
	slot->transfer_data = slot->scalar_data;
	slot->transfer_size = field->size;
	return true;
}

static void refill_download(CO_SDOclient_t *client,
			    er_gateway_command_slot_t *slot)
{
	if (slot->transfer_written < slot->transfer_size) {
		slot->transfer_written += CO_SDOclientDownloadBufWrite(
			client, slot->transfer_data + slot->transfer_written,
			slot->transfer_size - slot->transfer_written);
	}
}

static uint32_t start_download(er_gateway_t *gw, er_gateway_node_t *node,
			       er_gateway_command_slot_t *slot, uint16_t index,
			       uint8_t subindex, bool final)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);

	CO_SDOclientClose(client);
	slot->transfer_written = 0u;
	slot->transfer_final = final;
	slot->transfer_active = false;
	if (CO_SDOclientDownloadInitiate(client, index, subindex,
					 slot->transfer_size,
					 gw->config.sdo_timeout_ms, false) !=
	    CO_SDO_RT_ok_communicationEnd) {
		return CO_SDO_AB_NO_RESOURCE;
	}
	slot->transfer_active = true;
	refill_download(client, slot);
	return CO_SDO_AB_NONE;
}

static void start_next_write(er_gateway_t *gw, er_gateway_node_t *node,
			     er_gateway_command_slot_t *slot)
{
	uint32_t abort_code = CO_SDO_AB_NONE;

	if (slot->parameter != NULL) {
		const cJSON *entity;
		const cJSON *id;
		const cJSON *value;

		if (!configure_parts(slot->json, &entity, &id, &value) ||
		    !encode_text(slot, &slot->parameter->field, value->valuestring)) {
			finish_text(node, slot, "invalid_param");
			return;
		}
		abort_code = start_download(gw, node, slot, slot->parameter->index,
					    slot->parameter->field.subindex, true);
	} else {
		while (slot->next_param < slot->command->param_count) {
			const hq_can_gateway_field_t *field =
				&slot->command->params[slot->next_param++];
			const cJSON *item = cJSON_GetObjectItemCaseSensitive(
				slot->json, field->name);

			if (item == NULL) {
				continue;
			}
			if (!encode_native(slot, field, item)) {
				finish_text(node, slot, "invalid_param");
				return;
			}
			abort_code = start_download(
				gw, node, slot, slot->command->index, field->subindex,
				slot->command->index == ER_GATEWAY_GAME_ACTIVE_INDEX);
			break;
		}
		if (abort_code == CO_SDO_AB_NONE && !slot->transfer_active &&
		    node->child_command_active) {
			memset(slot->scalar_data, 0, sizeof(slot->scalar_data));
			slot->scalar_data[0] = 1u;
			slot->transfer_data = slot->scalar_data;
			slot->transfer_size = 1u;
			abort_code = start_download(gw, node, slot, slot->command->index,
						    1u, true);
		}
	}
	if (abort_code != CO_SDO_AB_NONE && node->child_command_active) {
		finish_abort(node, slot, abort_code);
	}
}

void er_gateway_command_init_node(er_gateway_node_t *node)
{
	atomic_init(&node->child_command_ready, false);
	atomic_init(&node->child_command_head, 0u);
	atomic_init(&node->child_command_tail, 0u);
	memset(node->child_commands, 0, sizeof(node->child_commands));
	node->child_command_active = false;
	atomic_init(&node->game_command_pending, false);
	atomic_init(&node->game_retry_now, false);
	node->game_sdo_active = false;
	node->game_sync_failed = false;
	node->game_wait_operational = false;
	node->game_retry_wait = false;
	node->game_backoff_ms = 0u;
}

void er_gateway_command_reset(er_gateway_t *gw, er_gateway_node_t *node)
{
	char response[64];
	size_t index;

	lock_commands(gw);
	atomic_store_explicit(&node->child_command_ready, false,
			      memory_order_release);
	if (node->child_command_active) {
		er_gateway_command_slot_t *slot =
			&node->child_commands[atomic_load_explicit(
				&node->child_command_tail, memory_order_relaxed) %
			CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE];

		if (slot->transfer_active) {
			CO_SDOclientClose(er_gateway_sdo_client(gw, node));
			slot->transfer_active = false;
		}
	}
	unlock_commands(gw);
	if (node->game_sdo_active) {
		CO_SDOclientClose(er_gateway_sdo_client(gw, node));
		node->game_sdo_active = false;
	}
	node->game_sync_failed = false;

	for (index = 0u; index < CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE; index++) {
		er_gateway_command_slot_t *slot = &node->child_commands[index];

		if (slot->defer_token != NULL) {
			/* Given up by the gateway, not refused by the node: not
			 * a device-state abort, which means `failsafe`. */
			format_abort_response(response, sizeof(response),
					      (uint32_t)CO_SDO_AB_GENERAL);
			(void)hq_integration_publish_deferred_result(
				slot->defer_token, HQ_INTEGRATION_COMMAND_REJECTED, response);
		}
		cJSON_Delete(slot->json);
		free(slot->payload_json);
	}
	lock_commands(gw);
	memset(node->child_commands, 0, sizeof(node->child_commands));
	atomic_store_explicit(&node->child_command_head, 0u, memory_order_relaxed);
	atomic_store_explicit(&node->child_command_tail, 0u, memory_order_relaxed);
	node->child_command_active = false;
	unlock_commands(gw);
	/* The node is new again: it gets the game state. */
	er_gateway_command_resync(gw, node);
}

bool er_gateway_command_step(er_gateway_t *gw, er_gateway_node_t *node,
			     uint32_t elapsed_us, bool online)
{
	er_gateway_command_slot_t *slot;
	unsigned int tail;
	bool started = false;

	if (game_write_step(gw, node, elapsed_us, online)) {
		return true;
	}
	if (!command_pending(node)) {
		return false;
	}
	tail = atomic_load_explicit(&node->child_command_tail,
				    memory_order_relaxed);
	slot = &node->child_commands[tail % CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE];
	if (!node->child_initial_sdo_done ||
	    node->child_initial_sdo_active || node->child_fifo.sdo_active ||
	    node->ident_state != ER_GATEWAY_IDENT_READY) {
		return true;
	}
	if (!node->child_command_active) {
		node->child_command_active = true;
		slot->json = cJSON_ParseWithOpts(slot->payload_json, NULL, true);
		if (slot->json == NULL || !validate_root(slot)) {
			finish_text(node, slot, "invalid_param");
			return command_pending(node);
		}
	}
	for (;;) {
		CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
		CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
		CO_SDO_return_t result;

		if (!slot->transfer_active) {
			start_next_write(gw, node, slot);
			if (!node->child_command_active) {
				return command_pending(node);
			}
			started = true;
		}
		refill_download(client, slot);
		result = CO_SDOclientDownload(client, started ? 0u : elapsed_us,
					      false,
					      slot->transfer_written < slot->transfer_size,
					      &abort_code, NULL, NULL);
		started = false;
		if (result > 0) {
			return true;
		}
		slot->transfer_active = false;
		CO_SDOclientClose(client);
		if (result < 0) {
			finish_abort(node, slot, (uint32_t)abort_code);
			return command_pending(node);
		}
		if (slot->transfer_final) {
			finish_abort(node, slot, CO_SDO_AB_NONE);
			return command_pending(node);
		}
		elapsed_us = 0u;
	}
}

hq_integration_command_result_t
er_gateway_on_child_command(const char *device_id,
			    const hq_integration_command_t *command,
			    char *response_json, size_t response_size,
			    void *user_data)
{
	er_gateway_t *gw = user_data;
	er_gateway_node_t *node = NULL;
	const hq_can_gateway_device_t *device;
	const hq_can_gateway_command_t *command_desc = NULL;
	const hq_can_gateway_parameter_t *parameter_desc = NULL;
	char configure_wire_name[ER_GATEWAY_CONFIGURE_WIRE_MAX];
	size_t payload_size;
	unsigned int id;
	unsigned int head;
	unsigned int tail;
	er_gateway_command_slot_t *slot;
	char *payload;

	if (gw == NULL || device_id == NULL || command == NULL ||
	    command->name == NULL || command->payload_json == NULL) {
		return immediate_result(response_json, response_size, "invalid_param");
	}
	if (command->defer_token == NULL) {
		return immediate_result(response_json, response_size, "unsupported");
	}
	payload_size = strlen(command->payload_json) + 1u;
	if (payload_size > ER_GATEWAY_COMMAND_PAYLOAD_MAX) {
		return immediate_result(response_json, response_size, "invalid_param");
	}
	configure_wire_name[0] = '\0';
	if (strcmp(command->name, "configure") == 0) {
		cJSON *root = cJSON_ParseWithOpts(command->payload_json, NULL, true);
		const cJSON *entity;
		const cJSON *id_value;
		const cJSON *value;
		bool valid = root != NULL &&
			     configure_parts(root, &entity, &id_value, &value) &&
			     configure_wire(entity, id_value, configure_wire_name,
					    sizeof(configure_wire_name));

		cJSON_Delete(root);
		if (!valid) {
			return immediate_result(response_json, response_size,
						"invalid_param");
		}
	}
	payload = malloc(payload_size);
	if (payload == NULL) {
		return immediate_result(response_json, response_size, "no_memory");
	}
	memcpy(payload, command->payload_json, payload_size);
	lock_commands(gw);
	for (id = 0u; id < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; id++) {
		er_gateway_node_t *candidate = &gw->nodes[id];

		if (atomic_load_explicit(&candidate->child_command_ready,
					 memory_order_acquire) &&
		    strcmp(candidate->device_id, device_id) == 0) {
			node = candidate;
			break;
		}
	}
	if (node == NULL) {
		unlock_commands(gw);
		free(payload);
		return HQ_INTEGRATION_COMMAND_UNHANDLED;
	}
	if (node->child_revision_mismatch) {
		unlock_commands(gw);
		free(payload);
		return immediate_result(response_json, response_size,
					"revision_mismatch");
	}
	device = node_device(node);
	if (device == NULL) {
		unlock_commands(gw);
		free(payload);
		return immediate_result(response_json, response_size, "unknown_command");
	}
	if (strcmp(command->name, "configure") == 0) {
		parameter_desc = find_parameter(device, configure_wire_name);
		if (parameter_desc == NULL) {
			unlock_commands(gw);
			free(payload);
			return immediate_result(response_json, response_size,
						"invalid_param");
		}
	} else {
		command_desc = find_command(device, command->name);
		if (command_desc == NULL) {
			unlock_commands(gw);
			free(payload);
			return immediate_result(response_json, response_size,
						"unknown_command");
		}
	}
	head = atomic_load_explicit(&node->child_command_head,
				    memory_order_relaxed);
	tail = atomic_load_explicit(&node->child_command_tail,
				    memory_order_acquire);
	if (head - tail >= CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE) {
		unlock_commands(gw);
		free(payload);
		return immediate_result(response_json, response_size, "busy");
	}
	slot = &node->child_commands[head % CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE];
	memset(slot, 0, sizeof(*slot));
	slot->command = command_desc;
	slot->parameter = parameter_desc;
	slot->defer_token = command->defer_token;
	slot->payload_json = payload;
	atomic_store_explicit(&node->child_command_head, head + 1u,
			      memory_order_release);
	unlock_commands(gw);
	return HQ_INTEGRATION_COMMAND_DEFERRED;
}
