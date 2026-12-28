#include "hq_entity_mqtt.h"

#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "hq_config.h"

#define HQ_ENTITY_MQTT_ENTITY_ID_CAPACITY 41u
#define HQ_ENTITY_MQTT_EVENT_NAME_CAPACITY 49u
#define HQ_ENTITY_MQTT_COMMAND_RING_SLOTS (HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE + 1u)
#define HQ_ENTITY_MQTT_EVENT_RING_SLOTS (HQ_ENTITY_MQTT_EVENT_QUEUE_SIZE + 1u)
#define HQ_ENTITY_MQTT_HEARTBEAT_RING_SLOTS (HQ_ENTITY_MQTT_HEARTBEAT_QUEUE_SIZE + 1u)
#define HQ_ENTITY_MQTT_RESULT_RING_SLOTS (HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE + 1u)

typedef struct {
	hq_integration_command_t command;
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 1u];
	char payload[HQ_ENTITY_MQTT_COMMAND_PAYLOAD_MAX_BYTES];
} hq_entity_mqtt_command_slot_t;

/* The result of an executed command until the integration has taken it. */
typedef struct {
	void *defer_token;
	hq_integration_command_result_t outcome;
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];
} hq_entity_mqtt_result_slot_t;

typedef struct {
	char entity[HQ_ENTITY_MQTT_ENTITY_ID_CAPACITY];
	char name[HQ_ENTITY_MQTT_EVENT_NAME_CAPACITY];
	char data[HQ_ENTITY_MQTT_EVENT_DATA_MAX_BYTES];
	bool has_data;
} hq_entity_mqtt_event_slot_t;

typedef struct {
	hq_entity_t *dev;
	bool started;
	hq_entity_mqtt_command_slot_t commands[HQ_ENTITY_MQTT_COMMAND_RING_SLOTS];
	volatile unsigned int command_head;
	volatile unsigned int command_tail;
	volatile bool command_overflow;
	hq_entity_mqtt_event_slot_t events[HQ_ENTITY_MQTT_EVENT_RING_SLOTS];
	volatile unsigned int event_head;
	volatile unsigned int event_tail;
	volatile bool event_overflow;
	uint32_t heartbeats[HQ_ENTITY_MQTT_HEARTBEAT_RING_SLOTS];
	volatile unsigned int heartbeat_head;
	volatile unsigned int heartbeat_tail;
	volatile bool heartbeat_overflow;
	hq_entity_mqtt_heartbeat_observer_fn_t heartbeat_observer;
	void *heartbeat_observer_user;
	hq_entity_mqtt_state_members_fn_t state_members;
	void *state_members_user;
	bool heartbeat_valid;
	uint32_t heartbeat_seq;
	/* Owned by the stepping context. */
	hq_entity_mqtt_result_slot_t results[HQ_ENTITY_MQTT_RESULT_RING_SLOTS];
	unsigned int result_head;
	unsigned int result_tail;
	char state_scratch[HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	char last_state[HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	bool have_state;
} hq_entity_mqtt_context_t;

static hq_entity_mqtt_context_t s_adapter;

static unsigned int ring_load(const volatile unsigned int *value)
{
	return __atomic_load_n(value, __ATOMIC_ACQUIRE);
}

static void ring_store(volatile unsigned int *value, unsigned int new_value)
{
	__atomic_store_n(value, new_value, __ATOMIC_RELEASE);
}

static bool overflow_take(volatile bool *flag)
{
	return __atomic_exchange_n(flag, false, __ATOMIC_ACQUIRE);
}

static void overflow_set(volatile bool *flag)
{
	__atomic_store_n(flag, true, __ATOMIC_RELEASE);
}

static void keep_first_error(hq_integration_result_t *first,
			     hq_integration_result_t result)
{
	if (*first == HQ_INTEGRATION_OK && result != HQ_INTEGRATION_OK) {
		*first = result;
	}
}

static hq_integration_result_t entity_result(hq_entity_status_t status)
{
	return status == HQ_ENTITY_OK ? HQ_INTEGRATION_OK :
					 HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
}

static bool copy_text(char *destination, size_t capacity, const char *source)
{
	size_t length;

	if (source == NULL) {
		return false;
	}
	length = strlen(source);
	if (length >= capacity) {
		return false;
	}
	memcpy(destination, source, length + 1u);
	return true;
}

static bool json_add_value(cJSON *object, const char *id,
			   const hq_entity_value_t *value)
{
	if (object == NULL || id == NULL || value == NULL) {
		return false;
	}
	switch (value->type) {
	case HQ_ENTITY_VALUE_BOOL:
		return cJSON_AddBoolToObject(object, id, value->as.boolean) != NULL;
	case HQ_ENTITY_VALUE_UINT:
		return cJSON_AddNumberToObject(object, id,
					       (double)value->as.uint_value) != NULL;
	case HQ_ENTITY_VALUE_INT:
		return cJSON_AddNumberToObject(object, id,
					       (double)value->as.int_value) != NULL;
	case HQ_ENTITY_VALUE_FLOAT:
		return isfinite(value->as.float_value) &&
		       cJSON_AddNumberToObject(object, id,
					       (double)value->as.float_value) != NULL;
	case HQ_ENTITY_VALUE_STRING:
	case HQ_ENTITY_VALUE_ENUM:
		return value->as.string != NULL &&
		       cJSON_AddStringToObject(object, id, value->as.string) != NULL;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return false;
	}
}

static cJSON *json_add_object(cJSON *parent, const char *id)
{
	cJSON *object = cJSON_CreateObject();

	if (object == NULL) {
		return NULL;
	}
	if (!cJSON_AddItemToObject(parent, id, object)) {
		cJSON_Delete(object);
		return NULL;
	}
	return object;
}

static hq_integration_result_t build_state_document(hq_entity_t *dev,
						    char *output,
						    size_t capacity)
{
	const hq_entity_device_desc_t *desc = dev->desc;
	cJSON *root = cJSON_CreateObject();
	cJSON *params = NULL;
	char *printed = NULL;
	hq_integration_result_t result = HQ_INTEGRATION_ERR_NO_RESOURCE;
	size_t entity_index;

	if (root == NULL) {
		return result;
	}
	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];
		cJSON *entity_json = json_add_object(root, entity->id);
		size_t field_index;

		if (entity_json == NULL) {
			goto done;
		}
		for (field_index = 0; field_index < entity->state_count; field_index++) {
			const hq_entity_field_desc_t *field = &entity->state[field_index];
			hq_entity_value_t value;

			if (hq_entity_get_state(dev, entity->id, field->id, &value) !=
				    HQ_ENTITY_OK ||
			    !json_add_value(entity_json, field->id, &value)) {
				result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
				goto done;
			}
		}
	}
	if (!cJSON_AddBoolToObject(root, "failsafe",
				   hq_entity_is_failsafe(dev))) {
		goto done;
	}
	params = json_add_object(root, "params");
	if (params == NULL) {
		goto done;
	}
	for (entity_index = 0; entity_index <= desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity =
			entity_index < desc->entity_count ?
				&desc->entities[entity_index] : NULL;
		const hq_entity_field_desc_t *fields =
			entity == NULL ? desc->parameters : entity->parameters;
		size_t count = entity == NULL ? desc->parameter_count :
					      entity->parameter_count;
		const char *entity_id = entity == NULL ? NULL : entity->id;
		size_t field_index;

		for (field_index = 0; field_index < count; field_index++) {
			const hq_entity_field_desc_t *field = &fields[field_index];
			hq_entity_value_t value;
			char key[HQ_ENTITY_PARAM_KEY_CAPACITY];
			int written;

			if (hq_entity_param_get(dev, entity_id, field->id, &value) !=
			    HQ_ENTITY_OK) {
				result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
				goto done;
			}
			if (entity_id == NULL) {
				written = snprintf(key, sizeof(key), "%s", field->id);
			} else {
				written = snprintf(key, sizeof(key), "%s.%s",
						   entity_id, field->id);
			}
			if (written < 0 || (size_t)written >= sizeof(key) ||
			    !json_add_value(params, key, &value)) {
				result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
				goto done;
			}
		}
	}
	if (s_adapter.state_members != NULL &&
	    !s_adapter.state_members(root, s_adapter.state_members_user)) {
		goto done;
	}
	printed = cJSON_PrintUnformatted(root);
	if (printed == NULL) {
		goto done;
	}
	if (strlen(printed) >= capacity) {
		result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		goto done;
	}
	memcpy(output, printed, strlen(printed) + 1u);
	result = HQ_INTEGRATION_OK;

done:
	cJSON_free(printed);
	cJSON_Delete(root);
	return result;
}

static hq_integration_result_t publish_state_if_changed(hq_entity_t *dev)
{
	hq_integration_result_t result = build_state_document(
		dev, s_adapter.state_scratch, sizeof(s_adapter.state_scratch));

	if (result != HQ_INTEGRATION_OK) {
		return result;
	}
	if (s_adapter.have_state &&
	    strcmp(s_adapter.last_state, s_adapter.state_scratch) == 0) {
		return HQ_INTEGRATION_OK;
	}
	result = hq_integration_publish_state(s_adapter.state_scratch);
	if (result == HQ_INTEGRATION_OK) {
		memcpy(s_adapter.last_state, s_adapter.state_scratch,
		       strlen(s_adapter.state_scratch) + 1u);
		s_adapter.have_state = true;
	}
	return result;
}

static void entity_event_callback(hq_entity_t *dev, const char *entity,
				  const char *event,
				  const hq_entity_value_t *data, size_t count,
				  void *user)
{
	hq_entity_mqtt_context_t *adapter = user;
	hq_entity_mqtt_event_slot_t *slot;
	unsigned int head;
	unsigned int next;
	cJSON *object = NULL;
	char *printed = NULL;
	size_t index;

	(void)dev;
	if (!adapter->started) {
		return;
	}
	head = ring_load(&adapter->event_head);
	next = (head + 1u) % HQ_ENTITY_MQTT_EVENT_RING_SLOTS;
	if (next == ring_load(&adapter->event_tail)) {
		overflow_set(&adapter->event_overflow);
		return;
	}
	slot = &adapter->events[head];
	if (!copy_text(slot->entity, sizeof(slot->entity), entity) ||
	    !copy_text(slot->name, sizeof(slot->name), event) ||
	    (count > 0u && data == NULL)) {
		overflow_set(&adapter->event_overflow);
		return;
	}
	slot->has_data = count > 0u;
	slot->data[0] = '\0';
	if (count > 0u) {
		object = cJSON_CreateObject();
		if (object == NULL) {
			overflow_set(&adapter->event_overflow);
			return;
		}
		for (index = 0; index < count; index++) {
			if (!json_add_value(object, data[index].id, &data[index])) {
				cJSON_Delete(object);
				overflow_set(&adapter->event_overflow);
				return;
			}
		}
		printed = cJSON_PrintUnformatted(object);
		cJSON_Delete(object);
		if (printed == NULL ||
		    strlen(printed) >= sizeof(slot->data)) {
			cJSON_free(printed);
			overflow_set(&adapter->event_overflow);
			return;
		}
		memcpy(slot->data, printed, strlen(printed) + 1u);
		cJSON_free(printed);
	}
	ring_store(&adapter->event_head, next);
}

static hq_integration_command_result_t
command_callback(const hq_integration_command_t *command, char *response_json,
		 size_t response_size, void *user)
{
	hq_entity_mqtt_context_t *adapter = user;
	hq_entity_mqtt_command_slot_t *slot;
	unsigned int head;
	unsigned int next;
	const char *code = "rejected";
	const char *error = NULL;

	if (!adapter->started || command == NULL || command->name == NULL ||
	    command->payload_json == NULL || command->defer_token == NULL) {
		error = "invalid command";
	} else if (strlen(command->name) > HQ_INTEGRATION_COMMAND_NAME_MAX_LEN ||
		   strlen(command->payload_json) >=
			   HQ_ENTITY_MQTT_COMMAND_PAYLOAD_MAX_BYTES) {
		code = "malformed";
		error = "command too large";
	} else {
		head = ring_load(&adapter->command_head);
		next = (head + 1u) % HQ_ENTITY_MQTT_COMMAND_RING_SLOTS;
		if (next == ring_load(&adapter->command_tail)) {
			code = "busy";
			error = "command queue full";
		}
	}
	if (error != NULL) {
		overflow_set(&adapter->command_overflow);
		if (response_json != NULL && response_size > 0u) {
			(void)snprintf(response_json, response_size,
				       "{\"code\":\"%s\",\"error\":\"%s\"}",
				       code, error);
		}
		return HQ_INTEGRATION_COMMAND_REJECTED;
	}

	/* Both texts were checked against the size of the slot above. */
	slot = &adapter->commands[head];
	slot->command = *command;
	(void)copy_text(slot->name, sizeof(slot->name), command->name);
	(void)copy_text(slot->payload, sizeof(slot->payload),
			command->payload_json);
	slot->command.name = slot->name;
	slot->command.payload_json = slot->payload;
	ring_store(&adapter->command_head, next);
	return HQ_INTEGRATION_COMMAND_DEFERRED;
}

static void heartbeat_callback(uint64_t ts_ms, uint32_t seq, void *user)
{
	hq_entity_mqtt_context_t *adapter = user;
	unsigned int head;
	unsigned int next;

	(void)ts_ms;
	if (!adapter->started) {
		return;
	}
	head = ring_load(&adapter->heartbeat_head);
	next = (head + 1u) % HQ_ENTITY_MQTT_HEARTBEAT_RING_SLOTS;
	if (next == ring_load(&adapter->heartbeat_tail)) {
		overflow_set(&adapter->heartbeat_overflow);
		return;
	}
	adapter->heartbeats[head] = seq;
	ring_store(&adapter->heartbeat_head, next);
}

static const hq_entity_command_desc_t *
find_command_desc(const hq_entity_t *dev, const char *wire_name)
{
	size_t entity_index;
	size_t command_index;

	for (command_index = 0; command_index < dev->desc->command_count;
	     command_index++) {
		const hq_entity_command_desc_t *command =
			&dev->desc->commands[command_index];

		if (command->wire_name != NULL &&
		    strcmp(command->wire_name, wire_name) == 0) {
			return command;
		}
	}
	for (entity_index = 0; entity_index < dev->desc->entity_count;
	     entity_index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[entity_index];

		for (command_index = 0; command_index < entity->command_count;
		     command_index++) {
			const hq_entity_command_desc_t *command =
				&entity->commands[command_index];

			if (command->wire_name != NULL &&
			    strcmp(command->wire_name, wire_name) == 0) {
				return command;
			}
		}
	}
	return NULL;
}

static bool json_number_to_value(const cJSON *item,
				 enum hq_entity_value_type type,
				 hq_entity_value_t *value)
{
	double number;

	if (!cJSON_IsNumber(item)) {
		return false;
	}
	number = item->valuedouble;
	if (!isfinite(number)) {
		return false;
	}
	if (type == HQ_ENTITY_VALUE_FLOAT) {
		if (number > (double)FLT_MAX || number < -(double)FLT_MAX) {
			return false;
		}
		value->as.float_value = (float)number;
		value->type = type;
		return isfinite(value->as.float_value);
	}
	if (type == HQ_ENTITY_VALUE_UINT) {
		uint32_t converted;

		if (number < 0.0 || number > (double)UINT32_MAX) {
			return false;
		}
		converted = (uint32_t)number;
		if ((double)converted != number) {
			return false;
		}
		value->as.uint_value = converted;
		value->type = type;
		return true;
	}
	if (type == HQ_ENTITY_VALUE_INT) {
		int32_t converted;

		if (number < (double)INT32_MIN || number > (double)INT32_MAX) {
			return false;
		}
		converted = (int32_t)number;
		if ((double)converted != number) {
			return false;
		}
		value->as.int_value = converted;
		value->type = type;
		return true;
	}
	return false;
}

static bool json_to_value(const cJSON *item, enum hq_entity_value_type type,
			  hq_entity_value_t *value)
{
	memset(value, 0, sizeof(*value));
	value->id = item->string;
	switch (type) {
	case HQ_ENTITY_VALUE_BOOL:
		if (!cJSON_IsBool(item)) {
			return false;
		}
		value->as.boolean = cJSON_IsTrue(item);
		value->type = type;
		return true;
	case HQ_ENTITY_VALUE_UINT:
	case HQ_ENTITY_VALUE_INT:
	case HQ_ENTITY_VALUE_FLOAT:
		return json_number_to_value(item, type, value);
	case HQ_ENTITY_VALUE_STRING:
	case HQ_ENTITY_VALUE_ENUM:
		if (!cJSON_IsString(item) || item->valuestring == NULL) {
			return false;
		}
		value->as.string = item->valuestring;
		value->type = type;
		return true;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return false;
	}
}

static bool decode_params(hq_entity_t *dev, const char *wire_name, cJSON *root,
			  hq_entity_value_t **params_out, size_t *count_out)
{
	const hq_entity_command_desc_t *command = find_command_desc(dev, wire_name);
	bool configure = strcmp(wire_name, "configure") == 0;
	cJSON *item;
	hq_entity_value_t *params;
	size_t count = 0u;
	size_t index = 0u;

	*params_out = NULL;
	*count_out = 0u;
	if (!cJSON_IsObject(root)) {
		return false;
	}
	if (command == NULL && !configure) {
		return true;
	}
	for (item = root->child; item != NULL; item = item->next) {
		count++;
	}
	if (count == 0u) {
		return true;
	}
	params = calloc(count, sizeof(*params));
	if (params == NULL) {
		return false;
	}
	for (item = root->child; item != NULL; item = item->next) {
		const hq_entity_field_desc_t *field = NULL;
		enum hq_entity_value_type type = HQ_ENTITY_VALUE_STRING;
		cJSON *previous;
		size_t field_index;

		if (item->string == NULL) {
			free(params);
			return false;
		}
		for (previous = root->child; previous != item; previous = previous->next) {
			if (previous->string != NULL &&
			    strcmp(previous->string, item->string) == 0) {
				free(params);
				return false;
			}
		}
		if (!configure) {
			for (field_index = 0; field_index < command->param_count;
			     field_index++) {
				if (command->params[field_index].id != NULL &&
				    strcmp(command->params[field_index].id,
					   item->string) == 0) {
					field = &command->params[field_index];
					break;
				}
			}
			if (field == NULL) {
				free(params);
				return false;
			}
			type = field->type;
		}
		if (!json_to_value(item, type, &params[index])) {
			free(params);
			return false;
		}
		index++;
	}
	*params_out = params;
	*count_out = count;
	return true;
}

static void build_command_result(const hq_entity_mqtt_command_slot_t *slot,
				 hq_entity_status_t status, const char *code,
				 const char *error,
				 hq_entity_mqtt_result_slot_t *kept)
{
	static const char fallback[] =
		"{\"code\":\"rejected\",\"error\":\"result unavailable\"}";
	cJSON *response = cJSON_CreateObject();
	char *printed = NULL;

	kept->defer_token = slot->command.defer_token;
	if (code == NULL) {
		code = status == HQ_ENTITY_OK ? "ok" : "rejected";
	}
	if (response != NULL &&
	    cJSON_AddStringToObject(response, "code", code) != NULL &&
	    (error == NULL ||
	     cJSON_AddStringToObject(response, "error", error) != NULL)) {
		printed = cJSON_PrintUnformatted(response);
	}
	cJSON_Delete(response);
	if (printed != NULL && strlen(printed) < sizeof(kept->response)) {
		kept->outcome = status == HQ_ENTITY_OK ?
					HQ_INTEGRATION_COMMAND_ACCEPTED :
					HQ_INTEGRATION_COMMAND_REJECTED;
		memcpy(kept->response, printed, strlen(printed) + 1u);
	} else {
		kept->outcome = HQ_INTEGRATION_COMMAND_REJECTED;
		memcpy(kept->response, fallback, sizeof(fallback));
	}
	cJSON_free(printed);
}

/*
 * Publish the kept results in command order. A result the integration could not
 * send stays, with every later one, for the next call.
 */
static hq_integration_result_t publish_kept_results(void)
{
	hq_integration_result_t first = HQ_INTEGRATION_OK;

	while (s_adapter.result_tail != s_adapter.result_head) {
		const hq_entity_mqtt_result_slot_t *kept =
			&s_adapter.results[s_adapter.result_tail];
		hq_integration_result_t published =
			hq_integration_publish_deferred_result(
				kept->defer_token, kept->outcome, kept->response);

		keep_first_error(&first, published);
		if (published == HQ_INTEGRATION_ERR_TRANSPORT ||
		    published == HQ_INTEGRATION_ERR_NOT_CONNECTED ||
		    published == HQ_INTEGRATION_ERR_NO_RESOURCE) {
			break;
		}
		s_adapter.result_tail = (s_adapter.result_tail + 1u) %
					HQ_ENTITY_MQTT_RESULT_RING_SLOTS;
	}
	return first;
}

static void dispatch_queued_command(hq_entity_t *dev,
				    hq_entity_mqtt_command_slot_t *slot,
				    hq_entity_mqtt_result_slot_t *kept)
{
	cJSON *root = NULL;
	hq_entity_value_t *params = NULL;
	size_t count = 0u;
	hq_entity_command_result_t command_result = { 0 };
	hq_entity_status_t status;

	if (find_command_desc(dev, slot->command.name) == NULL &&
	    strcmp(slot->command.name, "configure") != 0) {
		status = hq_entity_dispatch(dev, slot->command.name, NULL, 0u,
					    &command_result);
		build_command_result(slot, status, command_result.code,
				     command_result.error, kept);
		return;
	}
	root = cJSON_ParseWithOpts(slot->command.payload_json, NULL, true);
	if (root == NULL) {
		build_command_result(slot, HQ_ENTITY_ERR_INVALID_PARAM,
				     "invalid_param", "malformed JSON", kept);
		return;
	}
	if (!decode_params(dev, slot->command.name, root, &params, &count)) {
		cJSON_Delete(root);
		build_command_result(slot, HQ_ENTITY_ERR_INVALID_PARAM,
				     "invalid_param", "invalid command params",
				     kept);
		return;
	}
	status = hq_entity_dispatch(dev, slot->command.name, params, count,
				    &command_result);
	free(params);
	cJSON_Delete(root);
	build_command_result(slot, status, command_result.code,
			     command_result.error, kept);
}

static void apply_heartbeats(void)
{
	while (ring_load(&s_adapter.heartbeat_tail) !=
	       ring_load(&s_adapter.heartbeat_head)) {
		unsigned int tail = ring_load(&s_adapter.heartbeat_tail);
		uint32_t seq = s_adapter.heartbeats[tail];

		ring_store(&s_adapter.heartbeat_tail,
			   (tail + 1u) % HQ_ENTITY_MQTT_HEARTBEAT_RING_SLOTS);
		if (!s_adapter.heartbeat_valid || seq != s_adapter.heartbeat_seq) {
			s_adapter.heartbeat_valid = true;
			s_adapter.heartbeat_seq = seq;
			if (s_adapter.heartbeat_observer != NULL) {
				s_adapter.heartbeat_observer(
					seq, s_adapter.heartbeat_observer_user);
			}
		}
	}
}

hq_integration_result_t hq_entity_mqtt_set_heartbeat_observer(
	hq_entity_t *dev, hq_entity_mqtt_heartbeat_observer_fn_t observer, void *user)
{
	if (dev == NULL || !s_adapter.started || s_adapter.dev != dev) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	s_adapter.heartbeat_observer = observer;
	s_adapter.heartbeat_observer_user = observer != NULL ? user : NULL;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_entity_mqtt_set_state_members(
	hq_entity_t *dev, hq_entity_mqtt_state_members_fn_t members, void *user)
{
	if (dev == NULL || !s_adapter.started || s_adapter.dev != dev) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	s_adapter.state_members = members;
	s_adapter.state_members_user = members != NULL ? user : NULL;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_entity_mqtt_start(hq_entity_t *dev)
{
	hq_integration_result_t result;

	if (dev == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	if (!dev->initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (s_adapter.started) {
		return HQ_INTEGRATION_ERR_ALREADY_INITIALIZED;
	}
	memset(&s_adapter, 0, sizeof(s_adapter));
	s_adapter.dev = dev;
	s_adapter.started = true;
	if (hq_entity_on_event(dev, entity_event_callback, &s_adapter) !=
	    HQ_ENTITY_OK) {
		s_adapter.started = false;
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	result = hq_integration_on_command(command_callback, &s_adapter);
	if (result != HQ_INTEGRATION_OK) {
		s_adapter.started = false;
		(void)hq_entity_on_event(dev, NULL, NULL);
		memset(&s_adapter, 0, sizeof(s_adapter));
		return result;
	}
	result = hq_integration_on_controller_heartbeat(heartbeat_callback,
							&s_adapter);
	if (result != HQ_INTEGRATION_OK) {
		s_adapter.started = false;
		(void)hq_integration_on_command(NULL, NULL);
		(void)hq_entity_on_event(dev, NULL, NULL);
		memset(&s_adapter, 0, sizeof(s_adapter));
		return result;
	}
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_entity_mqtt_step(hq_entity_t *dev, uint32_t now_ms)
{
	hq_integration_result_t result = HQ_INTEGRATION_OK;
	hq_integration_result_t published_results;
	bool overflowed;

	(void)now_ms;
	if (dev == NULL || !s_adapter.started || s_adapter.dev != dev) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	/* Every flag is taken in this step: no short-circuit. */
	overflowed = overflow_take(&s_adapter.command_overflow);
	overflowed |= overflow_take(&s_adapter.event_overflow);
	overflowed |= overflow_take(&s_adapter.heartbeat_overflow);
	if (overflowed) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
	}
	apply_heartbeats();
	published_results = publish_kept_results();
	while (ring_load(&s_adapter.command_tail) !=
	       ring_load(&s_adapter.command_head)) {
		unsigned int tail = ring_load(&s_adapter.command_tail);
		unsigned int next = (s_adapter.result_head + 1u) %
				    HQ_ENTITY_MQTT_RESULT_RING_SLOTS;

		/* No room for another result: the command waits, unexecuted. */
		if (next == s_adapter.result_tail) {
			break;
		}
		dispatch_queued_command(
			dev, &s_adapter.commands[tail],
			&s_adapter.results[s_adapter.result_head]);
		s_adapter.result_head = next;
		ring_store(&s_adapter.command_tail,
			   (tail + 1u) % HQ_ENTITY_MQTT_COMMAND_RING_SLOTS);
		if (published_results == HQ_INTEGRATION_OK) {
			published_results = publish_kept_results();
		}
	}
	keep_first_error(&result, published_results);
	while (ring_load(&s_adapter.event_tail) != ring_load(&s_adapter.event_head)) {
		unsigned int tail = ring_load(&s_adapter.event_tail);
		hq_entity_mqtt_event_slot_t *slot = &s_adapter.events[tail];
		hq_integration_result_t published = hq_integration_publish_event(
			slot->entity, slot->name, slot->has_data ? slot->data : NULL);

		keep_first_error(&result, published);
		if (published != HQ_INTEGRATION_OK) {
			break;
		}
		ring_store(&s_adapter.event_tail,
			   (tail + 1u) % HQ_ENTITY_MQTT_EVENT_RING_SLOTS);
	}
	keep_first_error(&result, publish_state_if_changed(dev));
	return result;
}

void hq_entity_mqtt_stop(hq_entity_t *dev)
{
	if (!s_adapter.started || s_adapter.dev != dev) {
		return;
	}
	s_adapter.started = false;
	(void)hq_integration_on_command(NULL, NULL);
	(void)hq_integration_off_controller_heartbeat(heartbeat_callback, &s_adapter);
	(void)hq_entity_on_event(dev, NULL, NULL);
	memset(&s_adapter, 0, sizeof(s_adapter));
}
