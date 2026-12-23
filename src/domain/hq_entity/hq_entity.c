#include "hq_entity.h"

#include <math.h>
#include <string.h>

typedef struct {
	size_t index;
	const hq_entity_desc_t *entity;
	const hq_entity_field_desc_t *field;
} hq_entity_field_ref_t;

static bool hq_entity_known_type(enum hq_entity_value_type type)
{
	switch (type) {
	case HQ_ENTITY_VALUE_BOOL:
	case HQ_ENTITY_VALUE_UINT:
	case HQ_ENTITY_VALUE_INT:
	case HQ_ENTITY_VALUE_FLOAT:
	case HQ_ENTITY_VALUE_STRING:
	case HQ_ENTITY_VALUE_ENUM:
		return true;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return false;
	}
}

static hq_entity_status_t hq_entity_find_entity(const hq_entity_t *dev,
						const char *entity_id,
						const hq_entity_desc_t **result)
{
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (entity_id == NULL || result == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	for (index = 0; index < dev->desc->entity_count; index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[index];

		if (entity->id != NULL && strcmp(entity->id, entity_id) == 0) {
			*result = entity;
			return HQ_ENTITY_OK;
		}
	}
	return HQ_ENTITY_ERR_NOT_FOUND;
}

static bool hq_entity_find_command(const hq_entity_t *dev, const char *wire_name,
				   const hq_entity_desc_t **entity_out,
				   const hq_entity_command_desc_t **command_out)
{
	size_t entity_index;
	size_t command_index;

	if (dev->desc->commands != NULL) {
		for (command_index = 0; command_index < dev->desc->command_count;
		     command_index++) {
			const hq_entity_command_desc_t *command =
				&dev->desc->commands[command_index];

			if (command->wire_name != NULL &&
			    strcmp(command->wire_name, wire_name) == 0) {
				*entity_out = NULL;
				*command_out = command;
				return true;
			}
		}
	}
	for (entity_index = 0; entity_index < dev->desc->entity_count;
	     entity_index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[entity_index];

		if (entity->command_count > 0u && entity->commands == NULL) {
			continue;
		}
		for (command_index = 0; command_index < entity->command_count;
		     command_index++) {
			const hq_entity_command_desc_t *command =
				&entity->commands[command_index];

			if (command->wire_name != NULL &&
			    strcmp(command->wire_name, wire_name) == 0) {
				*entity_out = entity;
				*command_out = command;
				return true;
			}
		}
	}
	return false;
}

static hq_entity_handler_slot_t *
hq_entity_find_handler_slot(hq_entity_t *dev, const hq_entity_desc_t *entity)
{
	size_t index;

	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		if (dev->handlers[index].fn != NULL &&
		    dev->handlers[index].entity == entity) {
			return &dev->handlers[index];
		}
	}
	return NULL;
}

static bool hq_entity_numeric_bound(const hq_entity_field_desc_t *field,
				    const hq_entity_value_t *bound,
				    const hq_entity_value_t *value, bool minimum)
{
	if (bound->type == HQ_ENTITY_VALUE_NONE) {
		return true;
	}
	if (bound->type != field->type) {
		return false;
	}
	switch (field->type) {
	case HQ_ENTITY_VALUE_UINT:
		return minimum ? value->as.uint_value >= bound->as.uint_value
			       : value->as.uint_value <= bound->as.uint_value;
	case HQ_ENTITY_VALUE_INT:
		return minimum ? value->as.int_value >= bound->as.int_value
			       : value->as.int_value <= bound->as.int_value;
	case HQ_ENTITY_VALUE_FLOAT:
		return minimum ? value->as.float_value >= bound->as.float_value
			       : value->as.float_value <= bound->as.float_value;
	default:
		return false;
	}
}

static bool hq_entity_valid_param(const hq_entity_field_desc_t *field,
				  const hq_entity_value_t *value)
{
	size_t index;

	if (field->id == NULL || value->id == NULL ||
	    strcmp(field->id, value->id) != 0 || field->type != value->type) {
		return false;
	}
	switch (field->type) {
	case HQ_ENTITY_VALUE_BOOL:
		return true;
	case HQ_ENTITY_VALUE_UINT:
	case HQ_ENTITY_VALUE_INT:
		return hq_entity_numeric_bound(field, &field->min, value, true) &&
		       hq_entity_numeric_bound(field, &field->max, value, false);
	case HQ_ENTITY_VALUE_FLOAT:
		return isfinite(value->as.float_value) &&
		       hq_entity_numeric_bound(field, &field->min, value, true) &&
		       hq_entity_numeric_bound(field, &field->max, value, false);
	case HQ_ENTITY_VALUE_STRING:
		return value->as.string != NULL;
	case HQ_ENTITY_VALUE_ENUM:
		if (value->as.string == NULL || field->enum_values == NULL) {
			return false;
		}
		for (index = 0; index < field->enum_value_count; index++) {
			if (field->enum_values[index] != NULL &&
			    strcmp(value->as.string, field->enum_values[index]) == 0) {
				return true;
			}
		}
		return false;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return false;
	}
}

static bool hq_entity_valid_params(const hq_entity_command_desc_t *command,
				   const hq_entity_value_t *params, size_t count)
{
	size_t input_index;
	size_t field_index;

	if (command->param_count > 0u && command->params == NULL) {
		return false;
	}
	for (input_index = 0; input_index < count; input_index++) {
		const hq_entity_value_t *value = &params[input_index];
		const hq_entity_field_desc_t *field = NULL;
		size_t previous;

		if (value->id == NULL) {
			return false;
		}
		for (previous = 0; previous < input_index; previous++) {
			if (params[previous].id != NULL &&
			    strcmp(params[previous].id, value->id) == 0) {
				return false;
			}
		}
		for (field_index = 0; field_index < command->param_count;
		     field_index++) {
			if (command->params[field_index].id != NULL &&
			    strcmp(command->params[field_index].id, value->id) == 0) {
				field = &command->params[field_index];
				break;
			}
		}
		if (field == NULL || !hq_entity_valid_param(field, value)) {
			return false;
		}
	}
	for (field_index = 0; field_index < command->param_count; field_index++) {
		const hq_entity_field_desc_t *field = &command->params[field_index];
		bool present = false;

		if (!field->required) {
			continue;
		}
		for (input_index = 0; input_index < count; input_index++) {
			if (params[input_index].id != NULL && field->id != NULL &&
			    strcmp(params[input_index].id, field->id) == 0) {
				present = true;
				break;
			}
		}
		if (!present) {
			return false;
		}
	}
	return true;
}

static hq_entity_status_t hq_entity_command_error(
	hq_entity_command_result_t *result, hq_entity_status_t status,
	const char *code)
{
	result->code = code;
	result->error = NULL;
	return status;
}

static hq_entity_status_t hq_entity_find_field(const hq_entity_t *dev,
					       const char *entity_id,
					       const char *field_id,
					       hq_entity_field_ref_t *ref)
{
	size_t offset = 0;
	size_t entity_index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (entity_id == NULL || field_id == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}

	for (entity_index = 0; entity_index < dev->desc->entity_count;
	     entity_index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[entity_index];
		size_t field_index;

		if (strcmp(entity->id, entity_id) == 0) {
			for (field_index = 0; field_index < entity->state_count;
			     field_index++) {
				const hq_entity_field_desc_t *field =
					&entity->state[field_index];

				if (strcmp(field->id, field_id) == 0) {
					ref->index = offset + field_index;
					ref->entity = entity;
					ref->field = field;
					return HQ_ENTITY_OK;
				}
			}
			return HQ_ENTITY_ERR_NOT_FOUND;
		}
		offset += entity->state_count;
	}

	return HQ_ENTITY_ERR_NOT_FOUND;
}

static hq_entity_status_t hq_entity_resolve(const hq_entity_t *dev,
					    const char *entity_id,
					    const char *field_id,
					    enum hq_entity_value_type type,
					    hq_entity_field_ref_t *ref)
{
	hq_entity_status_t status = hq_entity_find_field(dev, entity_id, field_id,
							 ref);

	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (ref->field->type != type) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	return HQ_ENTITY_OK;
}

static hq_entity_status_t hq_entity_commit(hq_entity_t *dev,
					   const hq_entity_field_ref_t *ref,
					   const hq_entity_value_t *new_value)
{
	hq_entity_value_t *current = &dev->storage[ref->index];
	bool changed;

	switch (ref->field->type) {
	case HQ_ENTITY_VALUE_BOOL:
		changed = current->as.boolean != new_value->as.boolean;
		break;
	case HQ_ENTITY_VALUE_UINT:
		changed = current->as.uint_value != new_value->as.uint_value;
		break;
	case HQ_ENTITY_VALUE_INT:
		changed = current->as.int_value != new_value->as.int_value;
		break;
	case HQ_ENTITY_VALUE_FLOAT:
		changed = current->as.float_value != new_value->as.float_value;
		break;
	case HQ_ENTITY_VALUE_STRING:
	case HQ_ENTITY_VALUE_ENUM:
		changed = current->as.string == NULL ||
			  strcmp(current->as.string, new_value->as.string) != 0;
		break;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}

	if (!changed) {
		return HQ_ENTITY_OK;
	}

	current->as = new_value->as;
	if (dev->on_state_change != NULL) {
		dev->on_state_change(dev, ref->entity->id, ref->field->id, current,
				     dev->on_state_change_user);
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_init(hq_entity_t *dev,
				  const hq_entity_device_desc_t *desc,
				  hq_entity_value_t *storage,
				  size_t capacity)
{
	size_t total = 0;
	size_t entity_index;
	size_t output_index = 0;

	if (dev == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	memset(dev, 0, sizeof(*dev));
	if (desc == NULL || (desc->entity_count > 0u && desc->entities == NULL) ||
	    (capacity > 0u && storage == NULL)) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}

	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];
		size_t field_index;

		if (entity->id == NULL ||
		    (entity->state_count > 0u && entity->state == NULL) ||
		    entity->state_count > SIZE_MAX - total) {
			return HQ_ENTITY_ERR_INVALID_ARGUMENT;
		}
		for (field_index = 0; field_index < entity->state_count; field_index++) {
			const hq_entity_field_desc_t *field = &entity->state[field_index];

			if (field->id == NULL || !hq_entity_known_type(field->type) ||
			    (field->default_value.type != HQ_ENTITY_VALUE_NONE &&
			     field->default_value.type != field->type) ||
			    ((field->type == HQ_ENTITY_VALUE_STRING ||
			      field->type == HQ_ENTITY_VALUE_ENUM) &&
			     field->default_value.type == field->type &&
			     field->default_value.as.string == NULL)) {
				return HQ_ENTITY_ERR_INVALID_ARGUMENT;
			}
		}
		total += entity->state_count;
	}

	if (total > 0u && storage == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (capacity < total) {
		return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
	}

	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];
		size_t field_index;

		for (field_index = 0; field_index < entity->state_count; field_index++) {
			const hq_entity_field_desc_t *field = &entity->state[field_index];
			hq_entity_value_t *value = &storage[output_index++];

			memset(value, 0, sizeof(*value));
			value->id = field->id;
			value->type = field->type;
			if (field->default_value.type == field->type) {
				value->as = field->default_value.as;
			}
			if ((field->type == HQ_ENTITY_VALUE_STRING ||
			     field->type == HQ_ENTITY_VALUE_ENUM) &&
			    value->as.string == NULL) {
				value->as.string = "";
			}
		}
	}

	dev->desc = desc;
	dev->storage = storage;
	dev->capacity = capacity;
	dev->state_count = total;
	dev->initialized = true;
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_on_state_change(hq_entity_t *dev,
					     hq_entity_state_change_fn_t fn,
					     void *user)
{
	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	dev->on_state_change = fn;
	dev->on_state_change_user = fn != NULL ? user : NULL;
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_on_event(hq_entity_t *dev,
				      hq_entity_event_fn_t fn, void *user)
{
	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	dev->on_event = fn;
	dev->on_event_user = fn != NULL ? user : NULL;
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_emit(hq_entity_t *dev, const char *entity,
				  const char *event,
				  const hq_entity_value_t *data, size_t count)
{
	const hq_entity_desc_t *desc;
	hq_entity_status_t status;
	size_t index;

	if (event == NULL || (count > 0u && data == NULL)) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_find_entity(dev, entity, &desc);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (desc->event_count > 0u && desc->events == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	for (index = 0; index < desc->event_count; index++) {
		if (desc->events[index] != NULL &&
		    strcmp(desc->events[index], event) == 0) {
			if (dev->on_event != NULL) {
				dev->on_event(dev, desc->id, event, data, count,
					      dev->on_event_user);
			}
			return HQ_ENTITY_OK;
		}
	}
	return HQ_ENTITY_ERR_NOT_FOUND;
}

hq_entity_status_t hq_entity_register_handler(hq_entity_t *dev,
					      const char *entity,
					      hq_entity_handler_fn_t fn,
					      void *user)
{
	const hq_entity_desc_t *desc = NULL;
	hq_entity_handler_slot_t *slot;
	hq_entity_handler_slot_t *free_slot = NULL;
	hq_entity_status_t status;
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (entity != NULL) {
		status = hq_entity_find_entity(dev, entity, &desc);
		if (status != HQ_ENTITY_OK) {
			return status;
		}
	}
	slot = hq_entity_find_handler_slot(dev, desc);
	if (slot != NULL) {
		if (fn == NULL) {
			memset(slot, 0, sizeof(*slot));
		} else {
			slot->fn = fn;
			slot->user = user;
		}
		return HQ_ENTITY_OK;
	}
	if (fn == NULL) {
		return HQ_ENTITY_OK;
	}
	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		if (dev->handlers[index].fn == NULL) {
			free_slot = &dev->handlers[index];
			break;
		}
	}
	if (free_slot == NULL) {
		return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
	}
	free_slot->entity = desc;
	free_slot->fn = fn;
	free_slot->user = user;
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_dispatch(hq_entity_t *dev, const char *wire_name,
				      const hq_entity_value_t *params, size_t count,
				      hq_entity_command_result_t *result)
{
	const hq_entity_desc_t *entity;
	const hq_entity_command_desc_t *command;
	hq_entity_handler_slot_t *slot;
	hq_entity_status_t status;

	if (result != NULL) {
		result->code = NULL;
		result->error = NULL;
	}
	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (wire_name == NULL || result == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (!hq_entity_find_command(dev, wire_name, &entity, &command)) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_UNKNOWN_COMMAND,
					       "unknown_command");
	}
	if ((count > 0u && params == NULL) ||
	    !hq_entity_valid_params(command, params, count)) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	slot = hq_entity_find_handler_slot(dev, entity);
	if (slot == NULL) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_REJECTED,
					       "rejected");
	}
	result->code = "ok";
	status = slot->fn(dev, entity, command, params, count, result, slot->user);
	if (status != HQ_ENTITY_OK) {
		result->code = "rejected";
		return HQ_ENTITY_ERR_REJECTED;
	}
	result->code = "ok";
	result->error = NULL;
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_set_bool(hq_entity_t *dev, const char *entity,
				      const char *field, bool value)
{
	hq_entity_field_ref_t ref;
	hq_entity_value_t new_value = { 0 };
	hq_entity_status_t status = hq_entity_resolve(dev, entity, field,
						     HQ_ENTITY_VALUE_BOOL, &ref);

	if (status != HQ_ENTITY_OK) {
		return status;
	}
	new_value.as.boolean = value;
	return hq_entity_commit(dev, &ref, &new_value);
}

hq_entity_status_t hq_entity_set_uint(hq_entity_t *dev, const char *entity,
				      const char *field, uint32_t value)
{
	hq_entity_field_ref_t ref;
	hq_entity_value_t new_value = { 0 };
	hq_entity_status_t status = hq_entity_resolve(dev, entity, field,
						     HQ_ENTITY_VALUE_UINT, &ref);

	if (status != HQ_ENTITY_OK) {
		return status;
	}
	new_value.as.uint_value = value;
	return hq_entity_commit(dev, &ref, &new_value);
}

hq_entity_status_t hq_entity_set_int(hq_entity_t *dev, const char *entity,
				     const char *field, int32_t value)
{
	hq_entity_field_ref_t ref;
	hq_entity_value_t new_value = { 0 };
	hq_entity_status_t status = hq_entity_resolve(dev, entity, field,
						     HQ_ENTITY_VALUE_INT, &ref);

	if (status != HQ_ENTITY_OK) {
		return status;
	}
	new_value.as.int_value = value;
	return hq_entity_commit(dev, &ref, &new_value);
}

hq_entity_status_t hq_entity_set_string(hq_entity_t *dev, const char *entity,
					const char *field, const char *value)
{
	hq_entity_field_ref_t ref;
	hq_entity_value_t new_value = { 0 };
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_resolve(dev, entity, field, HQ_ENTITY_VALUE_STRING, &ref);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	new_value.as.string = value;
	return hq_entity_commit(dev, &ref, &new_value);
}

hq_entity_status_t hq_entity_get_bool(const hq_entity_t *dev, const char *entity,
				      const char *field, bool *value)
{
	hq_entity_field_ref_t ref;
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_resolve(dev, entity, field, HQ_ENTITY_VALUE_BOOL, &ref);
	if (status == HQ_ENTITY_OK) {
		*value = dev->storage[ref.index].as.boolean;
	}
	return status;
}

hq_entity_status_t hq_entity_get_uint(const hq_entity_t *dev, const char *entity,
				      const char *field, uint32_t *value)
{
	hq_entity_field_ref_t ref;
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_resolve(dev, entity, field, HQ_ENTITY_VALUE_UINT, &ref);
	if (status == HQ_ENTITY_OK) {
		*value = dev->storage[ref.index].as.uint_value;
	}
	return status;
}

hq_entity_status_t hq_entity_get_int(const hq_entity_t *dev, const char *entity,
				     const char *field, int32_t *value)
{
	hq_entity_field_ref_t ref;
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_resolve(dev, entity, field, HQ_ENTITY_VALUE_INT, &ref);
	if (status == HQ_ENTITY_OK) {
		*value = dev->storage[ref.index].as.int_value;
	}
	return status;
}

hq_entity_status_t hq_entity_get_string(const hq_entity_t *dev, const char *entity,
					const char *field, const char **value)
{
	hq_entity_field_ref_t ref;
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_resolve(dev, entity, field, HQ_ENTITY_VALUE_STRING, &ref);
	if (status == HQ_ENTITY_OK) {
		*value = dev->storage[ref.index].as.string;
	}
	return status;
}
