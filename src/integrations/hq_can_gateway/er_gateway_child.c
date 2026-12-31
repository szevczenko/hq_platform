#include "er_gateway_child.h"
#include "er_gateway_command.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "osal_log.h"

/* The event FIFO object of a node and its subindices (docs/CAN.md). */
#define ER_GATEWAY_FIFO_INDEX 0x2004u
#define ER_GATEWAY_FIFO_SUB_SEQ 1u
#define ER_GATEWAY_FIFO_SUB_ENTITY 2u
#define ER_GATEWAY_FIFO_SUB_CODE 3u
#define ER_GATEWAY_FIFO_SUB_LENGTH 4u
#define ER_GATEWAY_FIFO_SUB_DATA 5u
#define ER_GATEWAY_FIFO_SUB_ACK 6u
#define ER_GATEWAY_FIFO_SUB_LOST 8u
#define ER_GATEWAY_FIFO_SUB_BOOT_ID 9u
/* Pause after a failed transfer of the FIFO. */
#define ER_GATEWAY_FIFO_RETRY_MS 100u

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

static uint32_t read_le(const uint8_t *data, size_t width)
{
	uint32_t value = 0u;
	size_t index;

	for (index = 0u; index < width; index++) {
		value |= (uint32_t)data[index] << (index * 8u);
	}
	return value;
}

static void set_events_lost(er_gateway_node_t *node, uint16_t lost)
{
	if (lost != node->child_events_lost) {
		node->child_events_lost = lost;
		node->child_state_dirty = true;
	}
}

static void process_fifo_frame(er_gateway_node_t *node,
			       const hal_can_frame_t *frame)
{
	if (frame->len < HQ_CAN_GATEWAY_FIFO_TPDO_SIZE) {
		return;
	}
	node->child_fifo.newest = read_le(frame->data, 4u);
	set_events_lost(node, (uint16_t)read_le(&frame->data[4], 2u));
}

/* Nothing is known of the FIFO: it is read as soon as the node is ready. */
static void reset_fifo(er_gateway_node_t *node)
{
	memset(&node->child_fifo, 0, sizeof(node->child_fifo));
	node->child_fifo.pending = true;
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
	node->child_silent = false;
	reset_fifo(node);
}

void er_gateway_child_reset(er_gateway_t *gw, er_gateway_node_t *node)
{
	er_gateway_command_reset(gw, node);
	if (node->child_initial_sdo_active || node->child_fifo.sdo_active) {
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
	node->child_silent = false;
	reset_fifo(node);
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

		if (!state->valid) {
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
	/* Only while a write of the game state has failed. */
	if (node->game_sync_failed) {
		cJSON *sync = json_entity(root, "game_sync");

		if (sync == NULL ||
		    cJSON_AddBoolToObject(sync, "pending", true) == NULL) {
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

/* The data of one child event: the fields of the record and the event_id. */
static bool build_event_data(const hq_can_gateway_event_t *event,
			     const uint8_t data[HQ_CAN_GATEWAY_EVENT_DATA_SIZE],
			     const char *event_id, char *output, size_t capacity)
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
	if (event->field_count > 0u &&
	    hq_can_gateway_decode_tpdo(&layout, data,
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
	if (cJSON_AddStringToObject(root, "event_id", event_id) == NULL) {
		cJSON_Delete(root);
		return false;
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

/*
 * Publish the record held in RAM. False keeps it for the next step; a record
 * the tables cannot describe is dropped, so that it does not block the FIFO.
 */
static bool publish_record(er_gateway_node_t *node,
			   const hq_can_gateway_device_t *device)
{
	const er_gateway_event_fifo_t *fifo = &node->child_fifo;
	const hq_can_gateway_event_t *event = NULL;
	char event_id[ER_GATEWAY_DEVICE_ID_MAX + 24u];
	char data_json[ER_GATEWAY_CHILD_EVENT_JSON_MAX];
	size_t index;

	for (index = 0u; index < device->event_count; index++) {
		if (device->events[index]->entity_index == fifo->entity &&
		    device->events[index]->code == fifo->code) {
			event = device->events[index];
			break;
		}
	}
	(void)snprintf(event_id, sizeof(event_id), "%s-%08" PRIx32 "-%" PRIu32,
		       node->device_id, fifo->boot_id, fifo->seq);
	if (event == NULL || !build_event_data(event, fifo->data, event_id,
					       data_json, sizeof(data_json))) {
		osal_log_warning("[er-gateway] CAN node %u: event %" PRIu32
				 " (entity %u, code %u) dropped",
				 (unsigned)node->node_id, fifo->seq,
				 (unsigned)fifo->entity, (unsigned)fifo->code);
		return true;
	}
	return hq_integration_publish_child_event(node->device_id, event->entity,
						  event->name, data_json) ==
	       HQ_INTEGRATION_OK;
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

		if (tpdo == NULL || tpdo->field_count == 0u ||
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

/* Subindex and size of the object each step transfers. */
static uint8_t fifo_object(uint8_t step, size_t *size)
{
	switch (step) {
	case ER_GATEWAY_FIFO_BOOT_ID:
		*size = 4u;
		return ER_GATEWAY_FIFO_SUB_BOOT_ID;
	case ER_GATEWAY_FIFO_SEQ:
		*size = 4u;
		return ER_GATEWAY_FIFO_SUB_SEQ;
	case ER_GATEWAY_FIFO_ENTITY:
		*size = 1u;
		return ER_GATEWAY_FIFO_SUB_ENTITY;
	case ER_GATEWAY_FIFO_CODE:
		*size = 1u;
		return ER_GATEWAY_FIFO_SUB_CODE;
	case ER_GATEWAY_FIFO_LENGTH:
		*size = 1u;
		return ER_GATEWAY_FIFO_SUB_LENGTH;
	case ER_GATEWAY_FIFO_DATA:
		*size = HQ_CAN_GATEWAY_EVENT_DATA_SIZE;
		return ER_GATEWAY_FIFO_SUB_DATA;
	case ER_GATEWAY_FIFO_ACK:
		*size = 4u;
		return ER_GATEWAY_FIFO_SUB_ACK;
	default:
		*size = 2u;
		return ER_GATEWAY_FIFO_SUB_LOST;
	}
}

static bool fifo_start(er_gateway_t *gw, er_gateway_node_t *node)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
	er_gateway_event_fifo_t *fifo = &node->child_fifo;
	size_t size;
	uint8_t subindex = fifo_object(fifo->step, &size);
	uint8_t seq[4];
	size_t index;

	CO_SDOclientClose(client);
	if (fifo->step == ER_GATEWAY_FIFO_ACK) {
		for (index = 0u; index < sizeof(seq); index++) {
			seq[index] = (uint8_t)(fifo->seq >> (index * 8u));
		}
		if (CO_SDOclientDownloadInitiate(client, ER_GATEWAY_FIFO_INDEX,
						 subindex, size,
						 gw->config.sdo_timeout_ms,
						 false) !=
		    CO_SDO_RT_ok_communicationEnd) {
			return false;
		}
		(void)CO_SDOclientDownloadBufWrite(client, seq, sizeof(seq));
	} else {
		if (fifo->step == ER_GATEWAY_FIFO_SEQ) {
			fifo->probed = fifo->newest;
		}
		if (CO_SDOclientUploadInitiate(client, ER_GATEWAY_FIFO_INDEX,
					       subindex,
					       gw->config.sdo_timeout_ms,
					       false) !=
		    CO_SDO_RT_ok_communicationEnd) {
			return false;
		}
	}
	fifo->sdo_active = true;
	return true;
}

/* Take the value an upload returned and choose the next step. */
static void fifo_uploaded(er_gateway_node_t *node, const uint8_t *data)
{
	er_gateway_event_fifo_t *fifo = &node->child_fifo;
	uint32_t value;

	switch (fifo->step) {
	case ER_GATEWAY_FIFO_BOOT_ID:
		value = read_le(data, 4u);
		if (value != fifo->boot_id) {
			/* Another boot counts its events from the start. */
			fifo->boot_id = value;
			fifo->published = 0u;
		}
		fifo->step = ER_GATEWAY_FIFO_SEQ;
		break;
	case ER_GATEWAY_FIFO_SEQ:
		fifo->seq = read_le(data, 4u);
		if (fifo->seq == 0u) {
			fifo->step = ER_GATEWAY_FIFO_LOST;
		} else if (fifo->seq == fifo->published) {
			/* Only the acknowledge was lost. */
			fifo->step = ER_GATEWAY_FIFO_ACK;
		} else {
			memset(fifo->data, 0, sizeof(fifo->data));
			fifo->step = ER_GATEWAY_FIFO_ENTITY;
		}
		break;
	case ER_GATEWAY_FIFO_ENTITY:
		fifo->entity = data[0];
		fifo->step = ER_GATEWAY_FIFO_CODE;
		break;
	case ER_GATEWAY_FIFO_CODE:
		fifo->code = data[0];
		fifo->step = ER_GATEWAY_FIFO_LENGTH;
		break;
	case ER_GATEWAY_FIFO_LENGTH:
		fifo->length = data[0];
		fifo->step = fifo->length > 0u ? ER_GATEWAY_FIFO_DATA :
						 ER_GATEWAY_FIFO_PUBLISH;
		break;
	case ER_GATEWAY_FIFO_DATA:
		/* Bytes beyond the length are zero on the node. */
		memcpy(fifo->data, data, sizeof(fifo->data));
		fifo->step = ER_GATEWAY_FIFO_PUBLISH;
		break;
	default:
		set_events_lost(node, (uint16_t)read_le(data, 2u));
		fifo->pending = false;
		fifo->drained = fifo->probed;
		fifo->step = ER_GATEWAY_FIFO_IDLE;
		break;
	}
}

/*
 * Read and acknowledge the records of the event FIFO, one SDO transfer at a
 * time. The transfers of a record follow each other; the client is free while a
 * record waits to be published and between two records, which is when a command
 * gets it (@p blocked).
 */
static void fifo_step(er_gateway_t *gw, er_gateway_node_t *node,
		      const hq_can_gateway_device_t *device, uint32_t now,
		      uint32_t elapsed_us, bool online, bool blocked)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
	er_gateway_event_fifo_t *fifo = &node->child_fifo;

	if (device->event_fifo_cob_id_base == 0u) {
		return;
	}
	if (!online) {
		if (fifo->sdo_active) {
			CO_SDOclientClose(client);
			fifo->sdo_active = false;
		}
		/*
		 * A record that was read whole is still published. It is
		 * acknowledged when the node is heard again.
		 */
		if (fifo->step == ER_GATEWAY_FIFO_PUBLISH) {
			if (!publish_record(node, device)) {
				return;
			}
			fifo->published = fifo->seq;
		}
		fifo->step = ER_GATEWAY_FIFO_IDLE;
		return;
	}
	if (fifo->step == ER_GATEWAY_FIFO_IDLE) {
		if (blocked || (!fifo->pending && fifo->newest == fifo->drained) ||
		    (fifo->retry_wait &&
		     elapsed_ms(now, fifo->retry_ms) < ER_GATEWAY_FIFO_RETRY_MS)) {
			return;
		}
		fifo->retry_wait = false;
		fifo->pending = true;
		fifo->step = ER_GATEWAY_FIFO_BOOT_ID;
	}
	for (;;) {
		CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
		uint8_t data[HQ_CAN_GATEWAY_EVENT_DATA_SIZE] = { 0 };
		CO_SDO_return_t result;
		size_t size;
		bool started = false;

		if (fifo->step == ER_GATEWAY_FIFO_PUBLISH) {
			if (!publish_record(node, device)) {
				return;
			}
			fifo->published = fifo->seq;
			fifo->step = ER_GATEWAY_FIFO_ACK;
		}
		if (!fifo->sdo_active) {
			if (blocked) {
				return;
			}
			if (!fifo_start(gw, node)) {
				break;
			}
			started = true;
		}
		(void)fifo_object(fifo->step, &size);
		if (fifo->step == ER_GATEWAY_FIFO_ACK) {
			result = CO_SDOclientDownload(client,
						      started ? 0u : elapsed_us,
						      false, false, &abort_code,
						      NULL, NULL);
		} else {
			result = CO_SDOclientUpload(client,
						    started ? 0u : elapsed_us,
						    false, &abort_code, NULL,
						    NULL, NULL);
		}
		if (result > 0) {
			return;
		}
		if (result == 0 && fifo->step != ER_GATEWAY_FIFO_ACK &&
		    CO_SDOclientUploadBufRead(client, data, size) != size) {
			result = CO_SDO_RT_endedWithClientAbort;
		}
		CO_SDOclientClose(client);
		fifo->sdo_active = false;
		if (result < 0) {
			break;
		}
		if (fifo->step == ER_GATEWAY_FIFO_ACK) {
			fifo->drained = fifo->seq;
			fifo->step = ER_GATEWAY_FIFO_IDLE;
			return;
		}
		fifo_uploaded(node, data);
		if (fifo->step == ER_GATEWAY_FIFO_IDLE) {
			return;
		}
		elapsed_us = 0u;
	}
	/* A failed transfer: the record is read again from the start. */
	fifo->step = ER_GATEWAY_FIFO_IDLE;
	fifo->retry_wait = true;
	fifo->retry_ms = now;
}

void er_gateway_child_step(er_gateway_t *gw, er_gateway_node_t *node,
			   uint32_t now, uint32_t elapsed_us)
{
	const hq_can_gateway_device_t *device;
	er_gateway_bus_node_t *bus = &gw->bus[node->node_id];
	bool online;
	bool initial_pending;
	bool command_pending;
	size_t index;

	online = atomic_load_explicit(&bus->heartbeat_seen, memory_order_acquire) &&
		 elapsed_ms(now, atomic_load_explicit(&bus->last_heartbeat_ms,
						      memory_order_acquire)) <
			 gw->config.node_timeout_ms;
	if (node->child_added && !online) {
		node->child_silent = true;
	} else if (node->child_added && node->child_silent) {
		/* Back without a boot-up: what it missed is unknown. */
		node->child_silent = false;
		er_gateway_command_resync(gw, node);
		node->child_fifo.pending = true;
		node->child_fifo.retry_wait = false;
	}
	command_pending = er_gateway_command_step(gw, node, elapsed_us, online);
	if (!node->child_added) {
		return;
	}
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
	initial_pending = !node->child_initial_sdo_done &&
			  (node->game_sdo_active ||
			   (command_pending && node->child_command_active));
	if (!initial_pending) {
		initial_pending = initial_state_sdo_step(gw, node, device, elapsed_us);
	}
	if (!initial_pending) {
		atomic_store_explicit(&node->child_ready, true, memory_order_release);
	}
	for (;;) {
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
		if (index >= ER_GATEWAY_CHILD_TPDOS_MAX ||
		    frame.len < device->tpdos[index]->size) {
			continue;
		}
		memcpy(node->child_tpdos[index].data, frame.data, frame.len);
		node->child_tpdos[index].length = frame.len;
		node->child_tpdos[index].valid = true;
		node->child_state_dirty = true;
	}
	fifo_step(gw, node, device, now, elapsed_us, online,
		  initial_pending ||
			  (command_pending && !node->child_fifo.sdo_active));
	if (!initial_pending) {
		publish_state(gw, node, device);
	}
}
