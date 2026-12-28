#include "er_gateway_child.h"
#include "er_gateway_command.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "osal_log.h"

#define ER_GATEWAY_CHILD_EVENT_POLL_MS 50u

static const hq_can_gateway_device_t *node_device(const er_gateway_node_t *node)
{
	return (const hq_can_gateway_device_t *)atomic_load_explicit(
		&node->child_device, memory_order_acquire);
}

static uint32_t elapsed_ms(uint32_t now, uint32_t then)
{
	uint32_t elapsed = now - then;

	return (int32_t)elapsed < 0 ? 0u : elapsed;
}

static size_t tpdo_index(const hq_can_gateway_device_t *device, uint8_t node_id,
			 uint32_t can_id)
{
	const hq_can_gateway_tpdo_t *tpdo;
	size_t index;

	tpdo = hq_can_gateway_find_tpdo(device, can_id, node_id);
	if (tpdo == NULL) {
		return ER_GATEWAY_CHILD_TPDOS_MAX;
	}
	for (index = 0u; index < device->tpdo_count &&
			index < ER_GATEWAY_CHILD_TPDOS_MAX;
		index++) {
		if (device->tpdos[index] == tpdo) {
			return index;
		}
	}
	return ER_GATEWAY_CHILD_TPDOS_MAX;
}

static bool is_fifo_frame(const hq_can_gateway_device_t *device,
			  uint8_t node_id, uint32_t can_id)
{
	return device->event_fifo_cob_id_base != 0u &&
	       can_id == (uint32_t)device->event_fifo_cob_id_base + node_id;
}

static void process_fifo_frame(er_gateway_node_t *node,
			       const hal_can_frame_t *frame)
{
	uint16_t lost;

	if (frame->len < HQ_CAN_GATEWAY_FIFO_TPDO_SIZE) {
		return;
	}
	lost = (uint16_t)(frame->data[4] | ((uint16_t)frame->data[5] << 8));
	if (lost != node->child_events_lost) {
		node->child_events_lost = lost;
		node->child_state_dirty = true;
	}
}

void er_gateway_child_init_node(er_gateway_node_t *node)
{
	er_gateway_command_init_node(node);
	atomic_init(&node->node_id, 0u);
	atomic_init(&node->child_device, 0u);
	atomic_init(&node->child_ready, false);
	atomic_init(&node->child_frame_head, 0u);
	atomic_init(&node->child_frame_tail, 0u);
	atomic_init(&node->child_frame_generation, 0u);
	atomic_init(&node->ident_state, ER_GATEWAY_IDENT_IDLE);
	memset(node->child_frames, 0, sizeof(node->child_frames));
	memset(node->child_frame_generations, 0,
	       sizeof(node->child_frame_generations));
	memset(node->child_tpdos, 0, sizeof(node->child_tpdos));
	memset(&node->child, 0, sizeof(node->child));
	memset(node->child_last_state, 0, sizeof(node->child_last_state));
	memset(node->child_event_record, 0, sizeof(node->child_event_record));
	node->contract_rev[0] = '\0';
	node->child_added = false;
	node->child_revision_mismatch = false;
	node->child_online = false;
	node->child_online_valid = false;
	node->child_state_dirty = false;
	node->child_state_published = false;
	node->child_events_lost = 0u;
	node->child_initial_tpdo_index = 0u;
	node->child_initial_field_index = 0u;
	node->child_initial_sdo_active = false;
	node->child_initial_sdo_done = false;
	node->child_event_cursor = 0u;
	node->child_event_tpdo_index = ER_GATEWAY_CHILD_TPDOS_MAX;
	node->child_event_subindex = 0u;
	node->child_event_verify = false;
	node->child_event_verify_seq = 0u;
	node->child_event_last_poll_ms = 0u;
	node->child_event_poll_valid = false;
}

void er_gateway_child_reset(er_gateway_t *gw, er_gateway_node_t *node)
{
	er_gateway_command_reset(gw, node);
	if (node->child_initial_sdo_active || node->child_event_subindex != 0u) {
		CO_SDOclientClose(er_gateway_sdo_client(gw, node));
	}
	atomic_store_explicit(&node->child_ready, false, memory_order_release);
	/* After child_ready: a producer that reads the new generation also sees
	 * the slot closed. */
	atomic_fetch_add_explicit(&node->child_frame_generation, 1u,
				  memory_order_acq_rel);
	atomic_store_explicit(&node->child_device, 0u, memory_order_release);
	if (node->child_added) {
		(void)hq_integration_remove_child(node->device_id);
	}
	atomic_store_explicit(&node->child_frame_tail,
			      atomic_load_explicit(&node->child_frame_head,
						   memory_order_acquire),
			      memory_order_release);
	memset(node->child_tpdos, 0, sizeof(node->child_tpdos));
	memset(&node->child, 0, sizeof(node->child));
	memset(node->child_last_state, 0, sizeof(node->child_last_state));
	memset(node->child_event_record, 0, sizeof(node->child_event_record));
	node->contract_rev[0] = '\0';
	node->child_added = false;
	node->child_revision_mismatch = false;
	node->child_online = false;
	node->child_online_valid = false;
	node->child_state_dirty = false;
	node->child_state_published = false;
	node->child_events_lost = 0u;
	node->child_initial_tpdo_index = 0u;
	node->child_initial_field_index = 0u;
	node->child_initial_sdo_active = false;
	node->child_initial_sdo_done = false;
	node->child_event_cursor = 0u;
	node->child_event_tpdo_index = ER_GATEWAY_CHILD_TPDOS_MAX;
	node->child_event_subindex = 0u;
	node->child_event_verify = false;
	node->child_event_verify_seq = 0u;
	node->child_event_last_poll_ms = 0u;
	node->child_event_poll_valid = false;
}

void er_gateway_child_identified(er_gateway_t *gw, er_gateway_node_t *node)
{
	const hq_can_gateway_device_t *device;
	bool mismatch;

	if (node->child_added) {
		return;
	}
	device = hq_can_gateway_find_device(gw->config.devices,
					    gw->config.device_count,
					    node->product_code);
	mismatch = device != NULL && device->revision != node->revision;
	(void)snprintf(node->contract_rev, sizeof(node->contract_rev),
		       "%08" PRIx32, node->revision);
	memset(&node->child, 0, sizeof(node->child));
	node->child.id = node->device_id;
	node->child.name = node->device_id;
	node->child.device_type = device != NULL ? device->device_type : NULL;
	node->child.contract_rev = node->contract_rev;
	node->child.fw_version = gw->config.fw_version;
	node->child.meta_entities_json =
		device != NULL && device->meta_entities_json != NULL ?
			device->meta_entities_json :
			"[]";
	node->child.unsupported = device == NULL;
	node->child.revision_mismatch = mismatch;
	node->child_revision_mismatch = mismatch;
	if (mismatch) {
		osal_log_warning("[er-gateway] CAN node %u: %s revision %08" PRIx32
				 ", expected %08" PRIx32,
				 (unsigned)node->node_id, device->device_type,
				 node->revision, device->revision);
		/* Its layout may differ: nothing of the tables applies. */
		device = NULL;
	}
	atomic_store_explicit(&node->child_device, (uintptr_t)device,
			      memory_order_release);
	atomic_store_explicit(&node->child_command_ready, true,
			      memory_order_release);
	if (hq_integration_add_child(&node->child) != HQ_INTEGRATION_OK) {
		er_gateway_node_refused(gw, node);
		return;
	}
	gw->rejected_nodes &= ~((uint32_t)1u << node->node_id);
	node->child_added = true;
	atomic_store_explicit(&node->child_ready, device == NULL,
			      memory_order_release);
}

bool er_gateway_child_frame_claim(const er_gateway_node_t *node,
				  unsigned int *generation)
{
	/* Read before child_ready: see er_gateway_child_reset(). */
	*generation = atomic_load_explicit(&node->child_frame_generation,
					   memory_order_acquire);
	return atomic_load_explicit(&node->child_ready, memory_order_acquire);
}

void er_gateway_child_frame_push(er_gateway_node_t *node,
				 const hal_can_frame_t *frame,
				 unsigned int generation)
{
	unsigned int head = atomic_load_explicit(&node->child_frame_head,
						 memory_order_relaxed);
	unsigned int tail = atomic_load_explicit(&node->child_frame_tail,
						 memory_order_acquire);
	unsigned int slot = head % ER_GATEWAY_CHILD_QUEUE_SIZE;

	if (head - tail >= ER_GATEWAY_CHILD_QUEUE_SIZE) {
		return;
	}
	node->child_frames[slot] = *frame;
	node->child_frame_generations[slot] = (uint8_t)generation;
	atomic_store_explicit(&node->child_frame_head, head + 1u,
			      memory_order_release);
}

void er_gateway_child_on_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user)
{
	er_gateway_t *gw = user;
	unsigned int id;

	(void)can;
	if (frame->extended) {
		return;
	}
	if ((frame->id >= 0x581u && frame->id <= 0x67Fu) ||
	    (frame->id >= 0x701u && frame->id <= 0x77Fu)) {
		/* SDO and heartbeat COB-IDs never carry TPDO payloads. */
		return;
	}
	for (id = 0u; id < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; id++) {
		er_gateway_node_t *node = &gw->nodes[id];
		const hq_can_gateway_device_t *device;
		unsigned int generation;

		if (!er_gateway_child_frame_claim(node, &generation)) {
			continue;
		}
		device = node_device(node);
		if (device == NULL ||
		    (tpdo_index(device, atomic_load(&node->node_id), frame->id) >=
			     ER_GATEWAY_CHILD_TPDOS_MAX &&
		     !is_fifo_frame(device, atomic_load(&node->node_id),
				    frame->id))) {
			continue;
		}
		er_gateway_child_frame_push(node, frame, generation);
		return;
	}
}

static cJSON *json_entity(cJSON *root, const char *id)
{
	cJSON *entity = cJSON_GetObjectItemCaseSensitive(root, id);

	if (entity != NULL) {
		return cJSON_IsObject(entity) ? entity : NULL;
	}
	entity = cJSON_CreateObject();
	if (entity == NULL) {
		return NULL;
	}
	if (!cJSON_AddItemToObject(root, id, entity)) {
		cJSON_Delete(entity);
		return NULL;
	}
	return entity;
}

static bool json_add_value(cJSON *object, const hq_can_gateway_value_t *value)
{
	const char *id = value->field->field;

	switch (value->type) {
	case HQ_CAN_GATEWAY_VALUE_BOOL:
		return cJSON_AddBoolToObject(object, id, value->as.boolean) != NULL;
	case HQ_CAN_GATEWAY_VALUE_UINT:
		return cJSON_AddNumberToObject(object, id,
					       (double)value->as.uint_value) != NULL;
	case HQ_CAN_GATEWAY_VALUE_INT:
		return cJSON_AddNumberToObject(object, id,
					       (double)value->as.int_value) != NULL;
	case HQ_CAN_GATEWAY_VALUE_FLOAT:
		return cJSON_AddNumberToObject(object, id,
					       (double)value->as.float_value) != NULL;
	case HQ_CAN_GATEWAY_VALUE_STRING: {
		char text[UINT8_MAX + 1u];
		size_t length = value->as.string.length;

		if (length >= sizeof(text)) {
			return false;
		}
		memcpy(text, value->as.string.data, length);
		text[length] = '\0';
		return cJSON_AddStringToObject(object, id, text) != NULL;
	}
	case HQ_CAN_GATEWAY_VALUE_ENUM:
		return cJSON_AddStringToObject(object, id,
					       value->as.enum_value.name) != NULL;
	case HQ_CAN_GATEWAY_VALUE_HEX: {
		static const char digits[] = "0123456789abcdef";
		char text[2u * HQ_CAN_GATEWAY_HEX_MAX_LEN + 1u];
		size_t length = value->as.bytes.length;
		size_t index;

		if (length > HQ_CAN_GATEWAY_HEX_MAX_LEN) {
			return false;
		}
		for (index = 0u; index < length; index++) {
			uint8_t byte = value->as.bytes.data[index];

			text[index * 2u] = digits[byte >> 4];
			text[index * 2u + 1u] = digits[byte & 0x0fu];
		}
		text[length * 2u] = '\0';
		return cJSON_AddStringToObject(object, id, text) != NULL;
	}
	case HQ_CAN_GATEWAY_VALUE_BYTES: {
		cJSON *array = cJSON_CreateArray();
		size_t index;

		if (array == NULL) {
			return false;
		}
		for (index = 0u; index < value->as.bytes.length; index++) {
			cJSON *item = cJSON_CreateNumber(value->as.bytes.data[index]);

			if (item == NULL || !cJSON_AddItemToArray(array, item)) {
				cJSON_Delete(item);
				cJSON_Delete(array);
				return false;
			}
		}
		if (!cJSON_AddItemToObject(object, id, array)) {
			cJSON_Delete(array);
			return false;
		}
		return true;
	}
	default:
		return false;
	}
}

typedef enum {
	STATE_DOCUMENT_OK,
	STATE_DOCUMENT_TOO_LARGE,
	STATE_DOCUMENT_FAILED,
} state_document_t;

static state_document_t
build_state_document(const hq_can_gateway_device_t *device,
				 const er_gateway_node_t *node, char *output,
				 size_t capacity)
{
	cJSON *root = cJSON_CreateObject();
	char *printed = NULL;
	size_t index;
	state_document_t result = STATE_DOCUMENT_FAILED;

	if (root == NULL) {
		return result;
	}
	for (index = 0u; index < device->tpdo_count &&
			index < ER_GATEWAY_CHILD_TPDOS_MAX;
		index++) {
		const hq_can_gateway_tpdo_t *tpdo = device->tpdos[index];
		const er_gateway_child_tpdo_state_t *state = &node->child_tpdos[index];
		hq_can_gateway_value_t values[HAL_CAN_MAX_DATA_LEN];
		size_t value_count = 0u;
		size_t value_index;

		if (!state->valid || tpdo->event) {
			continue;
		}
		if (hq_can_gateway_decode_tpdo(tpdo, state->data, state->length,
					       values, HAL_CAN_MAX_DATA_LEN,
					       &value_count) != HQ_CAN_GATEWAY_DECODE_OK) {
			goto done;
		}
		for (value_index = 0u; value_index < value_count; value_index++) {
			cJSON *entity = json_entity(root,
						    values[value_index].field->entity);

			if (entity == NULL ||
			    !json_add_value(entity, &values[value_index])) {
				goto done;
			}
		}
	}
	/* An object like the entities beside it, so that the document stays a
	 * valid set of entity states for every integration. */
	if (node->child_events_lost > 0u) {
		cJSON *lost = json_entity(root, "events_lost");

		if (lost == NULL ||
		    cJSON_AddNumberToObject(lost, "count",
					    node->child_events_lost) == NULL) {
			goto done;
		}
	}
	printed = cJSON_PrintUnformatted(root);
	if (printed == NULL) {
		goto done;
	}
	if (strlen(printed) >= capacity) {
		result = STATE_DOCUMENT_TOO_LARGE;
		goto done;
	}
	memcpy(output, printed, strlen(printed) + 1u);
	result = STATE_DOCUMENT_OK;

done:
	cJSON_free(printed);
	cJSON_Delete(root);
	return result;
}

static void publish_state(er_gateway_t *gw, er_gateway_node_t *node,
			  const hq_can_gateway_device_t *device)
{
	char *document = gw->state_document;

	if (!node->child_state_dirty) {
		return;
	}
	switch (build_state_document(device, node, document,
				     sizeof(gw->state_document))) {
	case STATE_DOCUMENT_OK:
		break;
	case STATE_DOCUMENT_TOO_LARGE: {
		uint32_t bit = (uint32_t)1u << node->node_id;

		if ((gw->oversize_state_nodes & bit) == 0u) {
			gw->oversize_state_nodes |= bit;
			osal_log_warning("[er-gateway] CAN node %u: state over "
					 "%u bytes, not published",
					 (unsigned)node->node_id,
					 (unsigned)CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX);
		}
		/* The next change builds it again. */
		node->child_state_dirty = false;
		return;
	}
	default:
		return;
	}
	if (node->child_state_published &&
	    strcmp(document, node->child_last_state) == 0) {
		node->child_state_dirty = false;
		return;
	}
	if (hq_integration_publish_child_state(node->device_id, document) !=
	    HQ_INTEGRATION_OK) {
		return;
	}
	memcpy(node->child_last_state, document, strlen(document) + 1u);
	node->child_state_published = true;
	node->child_state_dirty = false;
}

static bool build_event_data(const hq_can_gateway_event_t *event,
			     const uint8_t data[HQ_CAN_GATEWAY_EVENT_DATA_SIZE],
			     char *output, size_t capacity)
{
	hq_can_gateway_tpdo_t layout;
	hq_can_gateway_value_t values[HQ_CAN_GATEWAY_EVENT_DATA_SIZE];
	size_t value_count = 0u;
	size_t index;
	cJSON *root;
	char *printed;
	bool ok = false;

	memset(&layout, 0, sizeof(layout));
	layout.size = HQ_CAN_GATEWAY_EVENT_DATA_SIZE;
	layout.fields = event->fields;
	layout.field_count = event->field_count;
	if (hq_can_gateway_decode_tpdo(&layout, data,
				       HQ_CAN_GATEWAY_EVENT_DATA_SIZE, values,
				       HQ_CAN_GATEWAY_EVENT_DATA_SIZE,
				       &value_count) != HQ_CAN_GATEWAY_DECODE_OK) {
		return false;
	}
	root = cJSON_CreateObject();
	if (root == NULL) {
		return false;
	}
	for (index = 0u; index < value_count; index++) {
		if (!json_add_value(root, &values[index])) {
			cJSON_Delete(root);
			return false;
		}
	}
	printed = cJSON_PrintUnformatted(root);
	if (printed != NULL && strlen(printed) < capacity) {
		memcpy(output, printed, strlen(printed) + 1u);
		ok = true;
	}
	cJSON_free(printed);
	cJSON_Delete(root);
	return ok;
}

static bool flush_event(er_gateway_node_t *node,
			er_gateway_child_tpdo_state_t *state, size_t index)
{
	const hq_can_gateway_device_t *device = node_device(node);
	const hq_can_gateway_tpdo_t *tpdo = device->tpdos[index];
	const hq_can_gateway_event_t *event;
	const char *entity;
	char data_json[ER_GATEWAY_CHILD_EVENT_JSON_MAX];
	const char *data_argument = NULL;

	if (tpdo->field_count == 0u || tpdo->fields == NULL ||
	    tpdo->fields[0].entity == NULL) {
		return false;
	}
	entity = tpdo->fields[0].entity;
	event = hq_can_gateway_find_event(device, entity, state->pending_code);
	if (event == NULL) {
		state->event_seq = state->pending_seq;
		state->event_seq_valid = true;
		state->event_pending = false;
		return true;
	}
	if (event->field_count > 0u) {
		if (!build_event_data(event, state->pending_data, data_json,
				      sizeof(data_json))) {
			return false;
		}
		data_argument = data_json;
	}
	if (hq_integration_publish_child_event(node->device_id, event->entity,
					       event->name, data_argument) !=
	    HQ_INTEGRATION_OK) {
		return false;
	}
	state->event_seq = state->pending_seq;
	state->event_seq_valid = true;
	state->event_pending = false;
	return true;
}

static bool process_event_record(er_gateway_node_t *node, size_t index,
				 uint8_t sequence, uint8_t code,
				 const uint8_t data[HQ_CAN_GATEWAY_EVENT_DATA_SIZE])
{
	er_gateway_child_tpdo_state_t *state = &node->child_tpdos[index];

	if (state->event_pending && !flush_event(node, state, index)) {
		return false;
	}
	if (!state->event_seq_valid) {
		state->event_seq = sequence;
		state->event_seq_valid = true;
		return true;
	}
	if (state->event_seq == sequence) {
		return true;
	}
	state->pending_seq = sequence;
	state->pending_code = code;
	memcpy(state->pending_data, data, HQ_CAN_GATEWAY_EVENT_DATA_SIZE);
	state->event_pending = true;
	return flush_event(node, state, index);
}

static bool process_event_frame(er_gateway_node_t *node, size_t index,
				const hal_can_frame_t *frame)
{
	const hq_can_gateway_device_t *device = node_device(node);
	const hq_can_gateway_tpdo_t *tpdo = device->tpdos[index];
	hq_can_gateway_value_t values[HAL_CAN_MAX_DATA_LEN];
	const hq_can_gateway_value_t *seq = NULL;
	const hq_can_gateway_value_t *code = NULL;
	const hq_can_gateway_value_t *data = NULL;
	uint8_t record[HQ_CAN_GATEWAY_EVENT_DATA_SIZE] = { 0 };
	size_t value_count = 0u;
	size_t index_value;

	if (hq_can_gateway_decode_tpdo(tpdo, frame->data, frame->len, values,
				       HAL_CAN_MAX_DATA_LEN,
				       &value_count) != HQ_CAN_GATEWAY_DECODE_OK) {
		return true;
	}
	for (index_value = 0u; index_value < value_count; index_value++) {
		const char *field = values[index_value].field->field;

		if (strcmp(field, "seq") == 0) {
			seq = &values[index_value];
		} else if (strcmp(field, "code") == 0) {
			code = &values[index_value];
		} else if (strcmp(field, "data") == 0) {
			data = &values[index_value];
		}
	}
	if (seq == NULL || code == NULL || data == NULL ||
	    data->as.bytes.length != HQ_CAN_GATEWAY_EVENT_TPDO_DATA_SIZE) {
		return true;
	}
	memcpy(record, data->as.bytes.data, data->as.bytes.length);
	return process_event_record(node, index, (uint8_t)seq->as.uint_value,
				    (uint8_t)code->as.uint_value, record);
}

static void initial_state_next_tpdo(er_gateway_node_t *node)
{
	node->child_initial_tpdo_index++;
	node->child_initial_field_index = 0u;
}

static bool start_initial_state_read(er_gateway_t *gw, er_gateway_node_t *node,
				     const hq_can_gateway_device_t *device)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);

	while (device->tpdos != NULL &&
	       node->child_initial_tpdo_index < device->tpdo_count &&
	       node->child_initial_tpdo_index < ER_GATEWAY_CHILD_TPDOS_MAX) {
		size_t index = node->child_initial_tpdo_index;
		const hq_can_gateway_tpdo_t *tpdo = device->tpdos[index];
		er_gateway_child_tpdo_state_t *state = &node->child_tpdos[index];
		const hq_can_gateway_tpdo_field_t *field;

		if (tpdo == NULL || tpdo->event || tpdo->field_count == 0u ||
		    tpdo->fields == NULL || tpdo->size > sizeof(state->data)) {
			initial_state_next_tpdo(node);
			continue;
		}
		if (node->child_initial_field_index >= tpdo->field_count) {
			state->length = tpdo->size;
			state->valid = true;
			node->child_state_dirty = true;
			initial_state_next_tpdo(node);
			continue;
		}
		field = &tpdo->fields[node->child_initial_field_index];
		if (field->sdo_index == 0u || field->sdo_subindex == 0u ||
		    field->size == 0u || field->offset > tpdo->size ||
		    field->size > (size_t)tpdo->size - field->offset) {
			initial_state_next_tpdo(node);
			continue;
		}
		CO_SDOclientClose(client);
		if (CO_SDOclientUploadInitiate(client, field->sdo_index,
					       field->sdo_subindex,
					       gw->config.sdo_timeout_ms, false) !=
		    CO_SDO_RT_ok_communicationEnd) {
			initial_state_next_tpdo(node);
			continue;
		}
		node->child_initial_sdo_active = true;
		return true;
	}
	node->child_initial_sdo_done = true;
	return false;
}

static bool initial_state_sdo_step(er_gateway_t *gw, er_gateway_node_t *node,
				   const hq_can_gateway_device_t *device,
				   uint32_t elapsed_us)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
	CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
	const hq_can_gateway_tpdo_t *tpdo;
	const hq_can_gateway_tpdo_field_t *field;
	er_gateway_child_tpdo_state_t *state;
	CO_SDO_return_t result;
	size_t read_size = 0u;
	bool started = false;

	if (node->child_initial_sdo_done) {
		return false;
	}
	if (!node->child_initial_sdo_active) {
		if (!start_initial_state_read(gw, node, device)) {
			return false;
		}
		started = true;
	}
	result = CO_SDOclientUpload(client, started ? 0u : elapsed_us, false,
				    &abort_code, NULL, NULL, NULL);
	if (result > 0) {
		return true;
	}
	tpdo = device->tpdos[node->child_initial_tpdo_index];
	field = &tpdo->fields[node->child_initial_field_index];
	state = &node->child_tpdos[node->child_initial_tpdo_index];
	if (result == 0) {
		read_size = CO_SDOclientUploadBufRead(
			client, &state->data[field->offset], field->size);
	}
	CO_SDOclientClose(client);
	node->child_initial_sdo_active = false;
	if (result < 0 || read_size > field->size ||
	    (field->type != HQ_CAN_GATEWAY_VALUE_STRING &&
	     read_size != field->size)) {
		initial_state_next_tpdo(node);
	} else {
		if (read_size < field->size) {
			memset(&state->data[field->offset + read_size], 0,
			       field->size - read_size);
		}
		node->child_initial_field_index++;
	}
	return start_initial_state_read(gw, node, device);
}

static size_t tpdo_for_event(const hq_can_gateway_device_t *device,
			     const hq_can_gateway_event_t *event)
{
	size_t index;

	for (index = 0u; index < device->tpdo_count &&
			index < ER_GATEWAY_CHILD_TPDOS_MAX;
		index++) {
		const hq_can_gateway_tpdo_t *tpdo = device->tpdos[index];

		if (tpdo->field_count > 0u && tpdo->fields != NULL &&
		    tpdo->fields[0].entity != NULL &&
		    strcmp(tpdo->fields[0].entity, event->entity) == 0) {
			return index;
		}
	}
	return ER_GATEWAY_CHILD_TPDOS_MAX;
}

static bool select_event_record(er_gateway_node_t *node,
				const hq_can_gateway_device_t *device)
{
	while (node->child_event_cursor < device->event_count) {
		const hq_can_gateway_event_t *event =
			device->events[node->child_event_cursor];
		size_t index = tpdo_for_event(device, event);

		/* Event-only TPDOs need SDO just to seed their watermark. */
		if (index < ER_GATEWAY_CHILD_TPDOS_MAX &&
		    (!device->tpdos[index]->event ||
		     !node->child_tpdos[index].event_seq_valid)) {
			node->child_event_tpdo_index = index;
			node->child_event_subindex = 1u;
			node->child_event_verify = false;
			return true;
		}
		node->child_event_cursor++;
	}
	node->child_event_cursor = 0u;
	node->child_event_tpdo_index = ER_GATEWAY_CHILD_TPDOS_MAX;
	return false;
}

static void finish_event_record(er_gateway_node_t *node,
				const hq_can_gateway_device_t *device,
				uint32_t now)
{
	uint16_t index = device->events[node->child_event_cursor]->index;

	do {
		node->child_event_cursor++;
	} while (node->child_event_cursor < device->event_count &&
		 device->events[node->child_event_cursor]->index == index);
	if (node->child_event_cursor >= device->event_count) {
		node->child_event_cursor = 0u;
	}
	node->child_event_tpdo_index = ER_GATEWAY_CHILD_TPDOS_MAX;
	node->child_event_subindex = 0u;
	node->child_event_last_poll_ms = now;
	node->child_event_poll_valid = true;
}

static bool start_event_read(er_gateway_t *gw, er_gateway_node_t *node,
			     const hq_can_gateway_device_t *device)
{
	const hq_can_gateway_event_t *event =
		device->events[node->child_event_cursor];
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);

	CO_SDOclientClose(client);
	return CO_SDOclientUploadInitiate(client, event->index,
					  node->child_event_subindex,
					  gw->config.sdo_timeout_ms, false) ==
	       CO_SDO_RT_ok_communicationEnd;
}

static void event_sdo_step(er_gateway_t *gw, er_gateway_node_t *node,
			   const hq_can_gateway_device_t *device, uint32_t now,
			   uint32_t elapsed_us, bool online, bool blocked)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
	CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
	CO_SDO_return_t result;
	size_t expected;
	size_t offset;
	size_t read_size = 0u;

	if (!online) {
		if (node->child_event_subindex != 0u) {
			CO_SDOclientClose(client);
			node->child_event_subindex = 0u;
			node->child_event_tpdo_index = ER_GATEWAY_CHILD_TPDOS_MAX;
			node->child_event_verify = false;
		}
		return;
	}
	if (blocked || device->event_count == 0u) {
		return;
	}
	if (node->child_event_subindex != 0u) {
		result = CO_SDOclientUpload(client, elapsed_us, false, &abort_code,
					    NULL, NULL, NULL);
		if (result > 0) {
			return;
		}
		offset = (size_t)node->child_event_subindex - 1u;
		expected = node->child_event_subindex == 3u ?
				   HQ_CAN_GATEWAY_EVENT_DATA_SIZE : 1u;
		if (result == 0) {
			read_size = CO_SDOclientUploadBufRead(
				client, &node->child_event_record[offset], expected);
		}
		CO_SDOclientClose(client);
		/* The data object holds 6 or 8 bytes, the rest reads as zero. */
		if (result < 0 || read_size > expected ||
		    (node->child_event_subindex == 3u ?
			     read_size < HQ_CAN_GATEWAY_EVENT_TPDO_DATA_SIZE :
			     read_size != expected)) {
			finish_event_record(node, device, now);
			return;
		}
		memset(&node->child_event_record[offset + read_size], 0,
		       expected - read_size);
		if (node->child_event_verify) {
			/* Sequence re-read after the data read: a change means an
			 * event was committed mid-sample, so discard it. */
			node->child_event_verify = false;
			if (node->child_event_record[0] != node->child_event_verify_seq) {
				finish_event_record(node, device, now);
				return;
			}
			(void)process_event_record(node, node->child_event_tpdo_index,
						   node->child_event_record[0],
						   node->child_event_record[1],
						   &node->child_event_record[2]);
			finish_event_record(node, device, now);
			return;
		}
		if (node->child_event_subindex < 3u) {
			node->child_event_subindex++;
			if (!start_event_read(gw, node, device)) {
				finish_event_record(node, device, now);
			}
			return;
		}
		node->child_event_verify = true;
		node->child_event_verify_seq = node->child_event_record[0];
		node->child_event_subindex = 1u;
		if (!start_event_read(gw, node, device)) {
			finish_event_record(node, device, now);
		}
		return;
	}
	if (node->child_event_poll_valid &&
	    elapsed_ms(now, node->child_event_last_poll_ms) <
		    ER_GATEWAY_CHILD_EVENT_POLL_MS) {
		return;
	}
	if (!select_event_record(node, device)) {
		node->child_event_last_poll_ms = now;
		node->child_event_poll_valid = true;
		return;
	}
	if (!start_event_read(gw, node, device)) {
		finish_event_record(node, device, now);
	}
}

void er_gateway_child_step(er_gateway_t *gw, er_gateway_node_t *node,
			   uint32_t now, uint32_t elapsed_us)
{
	const hq_can_gateway_device_t *device;
	er_gateway_bus_node_t *bus = &gw->bus[node->node_id];
	bool online;
	bool blocked = false;
	bool initial_pending;
	bool command_pending;
	size_t index;

	command_pending = er_gateway_command_step(gw, node, elapsed_us);
	if (!node->child_added) {
		return;
	}
	online = atomic_load_explicit(&bus->heartbeat_seen, memory_order_acquire) &&
		 elapsed_ms(now, atomic_load_explicit(&bus->last_heartbeat_ms,
						      memory_order_acquire)) <
			 gw->config.node_timeout_ms;
	if (!node->child_online_valid || online != node->child_online) {
		if (hq_integration_set_child_online(node->device_id, online) ==
		    HQ_INTEGRATION_OK) {
			node->child_online = online;
			node->child_online_valid = true;
		}
	}
	device = node_device(node);
	if (device == NULL) {
		return;
	}
	initial_pending = command_pending && node->child_command_active &&
			  !node->child_initial_sdo_done;
	if (!initial_pending) {
		initial_pending = initial_state_sdo_step(gw, node, device, elapsed_us);
	}
	if (!initial_pending) {
		atomic_store_explicit(&node->child_ready, true, memory_order_release);
	}
	for (index = 0u; index < device->tpdo_count &&
			index < ER_GATEWAY_CHILD_TPDOS_MAX;
		index++) {
		if (node->child_tpdos[index].event_pending &&
		    !flush_event(node, &node->child_tpdos[index], index)) {
			blocked = true;
			break;
		}
	}
	while (!blocked) {
		unsigned int tail = atomic_load_explicit(&node->child_frame_tail,
							 memory_order_relaxed);
		unsigned int head = atomic_load_explicit(&node->child_frame_head,
							 memory_order_acquire);
		hal_can_frame_t frame;
		uint8_t generation;

		if (tail == head) {
			break;
		}
		frame = node->child_frames[tail % ER_GATEWAY_CHILD_QUEUE_SIZE];
		generation = node->child_frame_generations
				     [tail % ER_GATEWAY_CHILD_QUEUE_SIZE];
		atomic_store_explicit(&node->child_frame_tail, tail + 1u,
				      memory_order_release);
		if (generation != (uint8_t)atomic_load_explicit(
					  &node->child_frame_generation,
					  memory_order_relaxed)) {
			/* Accepted for an earlier user of the slot. */
			continue;
		}
		if (is_fifo_frame(device, node->node_id, frame.id)) {
			process_fifo_frame(node, &frame);
			continue;
		}
		index = tpdo_index(device, node->node_id, frame.id);
		if (index >= ER_GATEWAY_CHILD_TPDOS_MAX) {
			continue;
		}
		if (device->tpdos[index]->event) {
			if (!node->child_tpdos[index].event_seq_valid) {
				continue;
			}
			blocked = !process_event_frame(node, index, &frame);
		} else {
			er_gateway_child_tpdo_state_t *state = &node->child_tpdos[index];

			if (frame.len < device->tpdos[index]->size) {
				continue;
			}
			memcpy(state->data, frame.data, frame.len);
			state->length = frame.len;
			state->valid = true;
			node->child_state_dirty = true;
		}
	}
	event_sdo_step(gw, node, device, now, elapsed_us, online,
		       blocked || initial_pending ||
			       (command_pending && node->child_event_subindex == 0u));
	if (!initial_pending) {
		publish_state(gw, node, device);
	}
}
