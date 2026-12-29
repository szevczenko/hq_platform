#include "hq_entity.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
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

static bool hq_entity_slot_used(const hq_entity_handler_slot_t *slot)
{
	return slot->fn != NULL || slot->on_param_changed != NULL ||
	       slot->on_failsafe != NULL || slot->on_reset != NULL;
}

static hq_entity_handler_slot_t *
hq_entity_find_handler_slot(hq_entity_t *dev, const hq_entity_desc_t *entity)
{
	size_t index;

	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		if (hq_entity_slot_used(&dev->handlers[index]) &&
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

static bool hq_entity_valid_value(const hq_entity_field_desc_t *field,
				  const hq_entity_value_t *value)
{
	size_t index;

	if (field->type != value->type) {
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
		return value->as.string != NULL &&
		       (field->max_length == 0u ||
			strlen(value->as.string) <= field->max_length);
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

static size_t hq_entity_string_max_length(const hq_entity_field_desc_t *field)
{
	return field->max_length != 0u ? field->max_length
				       : HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH;
}

/* A value the runtime is about to keep: a string has to fit its storage. */
static bool hq_entity_valid_stored(const hq_entity_field_desc_t *field,
				   const hq_entity_value_t *value)
{
	return hq_entity_valid_value(field, value) &&
	       (field->type != HQ_ENTITY_VALUE_STRING ||
		strlen(value->as.string) <= hq_entity_string_max_length(field));
}

static bool hq_entity_valid_param(const hq_entity_field_desc_t *field,
				  const hq_entity_value_t *value)
{
	return field->id != NULL && value->id != NULL &&
	       strcmp(field->id, value->id) == 0 &&
	       hq_entity_valid_value(field, value);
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

static hq_entity_status_t hq_entity_find_param(const hq_entity_t *dev,
					       const char *entity_id,
					       const char *param_id,
					       hq_entity_field_ref_t *ref)
{
	size_t offset;
	size_t entity_index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (param_id == NULL || ref == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	offset = dev->state_count;
	if (entity_id == NULL) {
		size_t param_index;

		for (param_index = 0; param_index < dev->desc->parameter_count;
		     param_index++) {
			const hq_entity_field_desc_t *field =
				&dev->desc->parameters[param_index];

			if (strcmp(field->id, param_id) == 0) {
				ref->index = offset + param_index;
				ref->entity = NULL;
				ref->field = field;
				return HQ_ENTITY_OK;
			}
		}
		return HQ_ENTITY_ERR_NOT_FOUND;
	}

	offset += dev->desc->parameter_count;
	for (entity_index = 0; entity_index < dev->desc->entity_count;
	     entity_index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[entity_index];
		size_t param_index;

		if (strcmp(entity->id, entity_id) == 0) {
			for (param_index = 0; param_index < entity->parameter_count;
			     param_index++) {
				const hq_entity_field_desc_t *field =
					&entity->parameters[param_index];

				if (strcmp(field->id, param_id) == 0) {
					ref->index = offset + param_index;
					ref->entity = entity;
					ref->field = field;
					return HQ_ENTITY_OK;
				}
			}
			return HQ_ENTITY_ERR_NOT_FOUND;
		}
		offset += entity->parameter_count;
	}
	return HQ_ENTITY_ERR_NOT_FOUND;
}

static hq_entity_status_t hq_entity_param_key(const hq_entity_field_ref_t *ref,
					      char *key, size_t capacity)
{
	int length;

	if (ref->entity == NULL) {
		length = snprintf(key, capacity, "%s", ref->field->id);
	} else {
		length = snprintf(key, capacity, "%s.%s", ref->entity->id,
				  ref->field->id);
	}
	if (length < 0 || (size_t)length >= capacity) {
		return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
	}
	return HQ_ENTITY_OK;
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

static bool hq_entity_value_equal(enum hq_entity_value_type type,
				  const hq_entity_value_t *left,
				  const hq_entity_value_t *right)
{
	switch (type) {
	case HQ_ENTITY_VALUE_BOOL:
		return left->as.boolean == right->as.boolean;
	case HQ_ENTITY_VALUE_UINT:
		return left->as.uint_value == right->as.uint_value;
	case HQ_ENTITY_VALUE_INT:
		return left->as.int_value == right->as.int_value;
	case HQ_ENTITY_VALUE_FLOAT:
		return left->as.float_value == right->as.float_value;
	case HQ_ENTITY_VALUE_STRING:
	case HQ_ENTITY_VALUE_ENUM:
		return left->as.string != NULL && right->as.string != NULL &&
		       strcmp(left->as.string, right->as.string) == 0;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return false;
	}
}

/* The descriptor's own string for a value that is inside the enum domain. */
static const char *hq_entity_enum_value(const hq_entity_field_desc_t *field,
					const char *text)
{
	size_t index;

	for (index = 0; index < field->enum_value_count; index++) {
		if (field->enum_values[index] != NULL &&
		    strcmp(text, field->enum_values[index]) == 0) {
			return field->enum_values[index];
		}
	}
	return "";
}

/* Takes over a validated value without keeping a pointer of the caller. */
static void hq_entity_store(hq_entity_value_t *current,
			    const hq_entity_field_desc_t *field,
			    const hq_entity_value_t *new_value)
{
	switch (field->type) {
	case HQ_ENTITY_VALUE_STRING:
		/* current points at the field's own bytes in the storage. */
		memmove((char *)current->as.string, new_value->as.string,
			strlen(new_value->as.string) + 1u);
		break;
	case HQ_ENTITY_VALUE_ENUM:
		current->as.string =
			hq_entity_enum_value(field, new_value->as.string);
		break;
	default:
		current->as = new_value->as;
		break;
	}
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
		changed = strcmp(current->as.string, new_value->as.string) != 0;
		break;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}

	if (!changed) {
		return HQ_ENTITY_OK;
	}

	hq_entity_store(current, ref->field, new_value);
	if (dev->on_state_change != NULL) {
		dev->on_state_change(dev, ref->entity->id, ref->field->id, current,
				     dev->on_state_change_user);
	}
	return HQ_ENTITY_OK;
}

static bool hq_entity_valid_field_desc(const hq_entity_field_desc_t *field)
{
	hq_entity_value_t default_value;

	if (field->id == NULL || !hq_entity_known_type(field->type)) {
		return false;
	}
	if (field->default_value.type == HQ_ENTITY_VALUE_NONE) {
		return true;
	}
	default_value = field->default_value;
	default_value.id = field->id;
	return hq_entity_valid_param(field, &default_value) &&
	       hq_entity_valid_stored(field, &default_value);
}

static bool hq_entity_valid_field_descs(const hq_entity_field_desc_t *fields,
					size_t count)
{
	size_t index;

	if (count > 0u && fields == NULL) {
		return false;
	}
	for (index = 0; index < count; index++) {
		if (!hq_entity_valid_field_desc(&fields[index])) {
			return false;
		}
	}
	return true;
}

/* Adds the string bytes of fields; false when the sum does not fit size_t. */
static bool hq_entity_add_string_bytes(const hq_entity_field_desc_t *fields,
				       size_t count, size_t *bytes)
{
	size_t index;

	for (index = 0; index < count; index++) {
		size_t length;

		if (fields[index].type != HQ_ENTITY_VALUE_STRING) {
			continue;
		}
		length = hq_entity_string_max_length(&fields[index]);
		/* Leave room for the rounding of HQ_ENTITY_STRING_SLOTS(). */
		if (length >= SIZE_MAX - sizeof(hq_entity_value_t) - *bytes) {
			return false;
		}
		*bytes += length + 1u;
	}
	return true;
}

static void hq_entity_init_field(hq_entity_value_t *value,
				 const hq_entity_field_desc_t *field,
				 char **strings)
{
	memset(value, 0, sizeof(*value));
	value->id = field->id;
	value->type = field->type;
	if (field->default_value.type == field->type) {
		value->as = field->default_value.as;
	}
	if (field->type == HQ_ENTITY_VALUE_STRING) {
		size_t size = hq_entity_string_max_length(field) + 1u;

		memset(*strings, 0, size);
		if (value->as.string != NULL) {
			memcpy(*strings, value->as.string,
			       strlen(value->as.string));
		}
		value->as.string = *strings;
		*strings += size;
	} else if (field->type == HQ_ENTITY_VALUE_ENUM) {
		value->as.string =
			value->as.string == NULL
				? ""
				: hq_entity_enum_value(field, value->as.string);
	}
}

static void hq_entity_init_fields(const hq_entity_field_desc_t *fields,
				  size_t count, hq_entity_value_t *storage,
				  size_t *output_index, char **strings)
{
	size_t index;

	for (index = 0; index < count; index++) {
		hq_entity_init_field(&storage[(*output_index)++], &fields[index],
				     strings);
	}
}

hq_entity_status_t hq_entity_init(hq_entity_t *dev,
				  const hq_entity_device_desc_t *desc,
				  hq_entity_value_t *storage,
				  size_t capacity)
{
	size_t state_total = 0;
	size_t parameter_total = 0;
	size_t total;
	size_t entity_index;
	size_t output_index = 0;
	size_t string_bytes = 0;
	char *strings;

	if (dev == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	memset(dev, 0, sizeof(*dev));
	if (desc == NULL || (desc->entity_count > 0u && desc->entities == NULL) ||
	    (capacity > 0u && storage == NULL) ||
	    !hq_entity_valid_field_descs(desc->parameters, desc->parameter_count)) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	parameter_total = desc->parameter_count;
	if (!hq_entity_add_string_bytes(desc->parameters, desc->parameter_count,
					&string_bytes)) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}

	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];

		if (entity->id == NULL ||
		    !hq_entity_valid_field_descs(entity->state, entity->state_count) ||
		    !hq_entity_valid_field_descs(entity->parameters,
						 entity->parameter_count) ||
		    entity->state_count > SIZE_MAX - state_total ||
		    entity->parameter_count > SIZE_MAX - parameter_total ||
		    !hq_entity_add_string_bytes(entity->state, entity->state_count,
						&string_bytes) ||
		    !hq_entity_add_string_bytes(entity->parameters,
						entity->parameter_count,
						&string_bytes)) {
			return HQ_ENTITY_ERR_INVALID_ARGUMENT;
		}
		state_total += entity->state_count;
		parameter_total += entity->parameter_count;
	}
	if (parameter_total > SIZE_MAX - state_total) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	total = state_total + parameter_total;

	if (total > 0u && storage == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (capacity < total ||
	    capacity - total < HQ_ENTITY_STRING_SLOTS(string_bytes)) {
		return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
	}
	/* The string bytes follow the value elements. */
	strings = total > 0u ? (char *)&storage[total] : NULL;

	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];

		hq_entity_init_fields(entity->state, entity->state_count, storage,
				      &output_index, &strings);
	}
	hq_entity_init_fields(desc->parameters, desc->parameter_count, storage,
			      &output_index, &strings);
	for (entity_index = 0; entity_index < desc->entity_count; entity_index++) {
		const hq_entity_desc_t *entity = &desc->entities[entity_index];

		hq_entity_init_fields(entity->parameters, entity->parameter_count,
				      storage, &output_index, &strings);
	}

	dev->desc = desc;
	dev->storage = storage;
	dev->capacity = capacity;
	dev->state_count = state_total;
	dev->parameter_count = parameter_total;
	dev->initialized = true;
	return HQ_ENTITY_OK;
}

static hq_entity_status_t hq_entity_commit_param(
	hq_entity_t *dev, const hq_entity_field_ref_t *ref,
	const hq_entity_value_t *new_value, bool persist)
{
	hq_entity_value_t *current = &dev->storage[ref->index];
	hq_entity_handler_slot_t *slot;

	if (hq_entity_value_equal(ref->field->type, current, new_value)) {
		return HQ_ENTITY_OK;
	}
	if (persist && dev->param_store.save != NULL) {
		char key[HQ_ENTITY_PARAM_KEY_CAPACITY];
		hq_entity_status_t status = hq_entity_param_key(ref, key, sizeof(key));

		if (status != HQ_ENTITY_OK) {
			return status;
		}
		status = dev->param_store.save(dev->param_store.context, key, new_value);
		if (status != HQ_ENTITY_OK) {
			return HQ_ENTITY_ERR_STORE;
		}
	}

	hq_entity_store(current, ref->field, new_value);
	slot = hq_entity_find_handler_slot(dev, ref->entity);
	if (slot != NULL && slot->on_param_changed != NULL) {
		slot->on_param_changed(dev, ref->entity, ref->field, current,
				       slot->on_param_changed_user);
	}
	if (dev->failsafe && slot != NULL && ref->entity != NULL &&
	    slot->on_failsafe != NULL) {
		slot->on_failsafe(dev, ref->entity, slot->on_failsafe_user);
	}
	return HQ_ENTITY_OK;
}

static hq_entity_status_t hq_entity_set_param(hq_entity_t *dev,
					      const char *entity,
					      const char *param,
					      const hq_entity_value_t *value,
					      bool persist, bool *changed)
{
	hq_entity_field_ref_t ref;
	hq_entity_value_t normalized;
	hq_entity_status_t status = hq_entity_find_param(dev, entity, param, &ref);

	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (value->id != NULL && strcmp(value->id, param) != 0) {
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
	if (value->type != ref.field->type) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	normalized = *value;
	normalized.id = ref.field->id;
	if (!hq_entity_valid_stored(ref.field, &normalized)) {
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
	if (changed != NULL) {
		*changed = !hq_entity_value_equal(ref.field->type,
						  &dev->storage[ref.index],
						  &normalized);
	}
	return hq_entity_commit_param(dev, &ref, &normalized, persist);
}

hq_entity_status_t hq_entity_param_set(hq_entity_t *dev, const char *entity,
					const char *param,
					const hq_entity_value_t *value)
{
	return hq_entity_set_param(dev, entity, param, value, true, NULL);
}

hq_entity_status_t hq_entity_param_apply(hq_entity_t *dev, const char *entity,
					  const char *param,
					  const hq_entity_value_t *value,
					  bool *changed)
{
	if (changed != NULL) {
		*changed = false;
	}
	return hq_entity_set_param(dev, entity, param, value, false, changed);
}

hq_entity_status_t hq_entity_param_save(hq_entity_t *dev, const char *entity,
					 const char *param)
{
	hq_entity_field_ref_t ref;
	char key[HQ_ENTITY_PARAM_KEY_CAPACITY];
	hq_entity_status_t status = hq_entity_find_param(dev, entity, param, &ref);

	if (status != HQ_ENTITY_OK || dev->param_store.save == NULL) {
		return status;
	}
	status = hq_entity_param_key(&ref, key, sizeof(key));
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	return dev->param_store.save(dev->param_store.context, key,
				     &dev->storage[ref.index]) == HQ_ENTITY_OK ?
		       HQ_ENTITY_OK :
		       HQ_ENTITY_ERR_STORE;
}

hq_entity_status_t hq_entity_param_get(const hq_entity_t *dev,
					const char *entity, const char *param,
					hq_entity_value_t *value)
{
	hq_entity_field_ref_t ref;
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_find_param(dev, entity, param, &ref);
	if (status == HQ_ENTITY_OK) {
		*value = dev->storage[ref.index];
	}
	return status;
}

static hq_entity_status_t hq_entity_load_fields(
	hq_entity_t *dev, const hq_entity_desc_t *entity,
	const hq_entity_field_desc_t *fields, size_t count, size_t *storage_index,
	hq_entity_status_t *rejected)
{
	size_t index;

	for (index = 0; index < count; index++) {
		hq_entity_field_ref_t ref;
		hq_entity_value_t loaded = { 0 };
		char key[HQ_ENTITY_PARAM_KEY_CAPACITY];
		hq_entity_status_t status;

		ref.index = (*storage_index)++;
		ref.entity = entity;
		ref.field = &fields[index];
		status = hq_entity_param_key(&ref, key, sizeof(key));
		if (status != HQ_ENTITY_OK) {
			return status;
		}
		loaded.id = ref.field->id;
		loaded.type = ref.field->type;
		status = dev->param_store.load(dev->param_store.context, key, &loaded);
		if (status == HQ_ENTITY_ERR_NOT_FOUND) {
			continue;
		}
		if (status != HQ_ENTITY_OK) {
			return HQ_ENTITY_ERR_STORE;
		}
		loaded.id = ref.field->id;
		if (!hq_entity_valid_stored(ref.field, &loaded)) {
			*rejected = HQ_ENTITY_ERR_INVALID_PARAM;
			continue;
		}
		status = hq_entity_commit_param(dev, &ref, &loaded, false);
		if (status != HQ_ENTITY_OK) {
			return status;
		}
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_param_load(hq_entity_t *dev,
					const hq_entity_param_store_t *store)
{
	size_t storage_index;
	size_t entity_index;
	hq_entity_status_t status;
	hq_entity_status_t rejected = HQ_ENTITY_OK;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (store == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	dev->param_store = *store;
	if (store->load == NULL) {
		return HQ_ENTITY_OK;
	}

	storage_index = dev->state_count;
	status = hq_entity_load_fields(dev, NULL, dev->desc->parameters,
				       dev->desc->parameter_count, &storage_index,
				       &rejected);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	for (entity_index = 0; entity_index < dev->desc->entity_count;
	     entity_index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[entity_index];

		status = hq_entity_load_fields(dev, entity, entity->parameters,
					       entity->parameter_count, &storage_index,
					       &rejected);
		if (status != HQ_ENTITY_OK) {
			return status;
		}
	}
	return rejected;
}

hq_entity_status_t hq_entity_on_param_changed(
	hq_entity_t *dev, const char *entity, hq_entity_param_change_fn_t fn,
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
	if (slot == NULL) {
		if (fn == NULL) {
			return HQ_ENTITY_OK;
		}
		for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
			if (!hq_entity_slot_used(&dev->handlers[index])) {
				free_slot = &dev->handlers[index];
				break;
			}
		}
		if (free_slot == NULL) {
			return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
		}
		slot = free_slot;
		slot->entity = desc;
	}
	slot->on_param_changed = fn;
	slot->on_param_changed_user = fn != NULL ? user : NULL;
	if (!hq_entity_slot_used(slot)) {
		memset(slot, 0, sizeof(*slot));
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_on_failsafe(hq_entity_t *dev, const char *entity,
					 hq_entity_failsafe_fn_t fn, void *user)
{
	const hq_entity_desc_t *desc;
	hq_entity_handler_slot_t *slot;
	hq_entity_handler_slot_t *free_slot = NULL;
	hq_entity_status_t status;
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (entity == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_find_entity(dev, entity, &desc);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	slot = hq_entity_find_handler_slot(dev, desc);
	if (slot == NULL) {
		if (fn == NULL) {
			return HQ_ENTITY_OK;
		}
		for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
			if (!hq_entity_slot_used(&dev->handlers[index])) {
				free_slot = &dev->handlers[index];
				break;
			}
		}
		if (free_slot == NULL) {
			return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
		}
		slot = free_slot;
		slot->entity = desc;
	}
	slot->on_failsafe = fn;
	slot->on_failsafe_user = fn != NULL ? user : NULL;
	if (!hq_entity_slot_used(slot)) {
		memset(slot, 0, sizeof(*slot));
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_on_reset(hq_entity_t *dev, const char *entity,
				      hq_entity_reset_fn_t fn, void *user)
{
	const hq_entity_desc_t *desc;
	hq_entity_handler_slot_t *slot;
	hq_entity_status_t status;
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (entity == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_find_entity(dev, entity, &desc);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	slot = hq_entity_find_handler_slot(dev, desc);
	if (slot == NULL) {
		if (fn == NULL) {
			return HQ_ENTITY_OK;
		}
		for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
			if (!hq_entity_slot_used(&dev->handlers[index])) {
				slot = &dev->handlers[index];
				break;
			}
		}
		if (slot == NULL) {
			return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
		}
		slot->entity = desc;
	}
	slot->on_reset = fn;
	slot->on_reset_user = fn != NULL ? user : NULL;
	if (!hq_entity_slot_used(slot)) {
		memset(slot, 0, sizeof(*slot));
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_set_game_active(hq_entity_t *dev, bool active)
{
	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	dev->game_active = active;
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_enter_failsafe(hq_entity_t *dev)
{
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (dev->failsafe) {
		return HQ_ENTITY_OK;
	}
	dev->failsafe = true;
	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		hq_entity_handler_slot_t *slot = &dev->handlers[index];

		if (slot->entity != NULL && slot->on_failsafe != NULL) {
			slot->on_failsafe(dev, slot->entity, slot->on_failsafe_user);
		}
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t hq_entity_clear_failsafe(hq_entity_t *dev)
{
	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	dev->failsafe = false;
	return HQ_ENTITY_OK;
}

bool hq_entity_is_game_active(const hq_entity_t *dev)
{
	return dev != NULL && dev->initialized && dev->game_active;
}

bool hq_entity_is_failsafe(const hq_entity_t *dev)
{
	return dev != NULL && dev->initialized && dev->failsafe;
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
		slot->fn = fn;
		slot->user = fn != NULL ? user : NULL;
		if (!hq_entity_slot_used(slot)) {
			memset(slot, 0, sizeof(*slot));
		}
		return HQ_ENTITY_OK;
	}
	if (fn == NULL) {
		return HQ_ENTITY_OK;
	}
	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		if (!hq_entity_slot_used(&dev->handlers[index])) {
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

static hq_entity_status_t hq_entity_parse_configure_value(
	const hq_entity_field_desc_t *field, const char *text,
	hq_entity_value_t *value)
{
	char *end = NULL;
	unsigned long unsigned_value;
	long signed_value;
	float float_value;

	if (text == NULL) {
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
	memset(value, 0, sizeof(*value));
	value->id = field->id;
	value->type = field->type;
	switch (field->type) {
	case HQ_ENTITY_VALUE_BOOL:
		if (strcmp(text, "true") == 0 || strcmp(text, "1") == 0) {
			value->as.boolean = true;
		} else if (strcmp(text, "false") == 0 || strcmp(text, "0") == 0) {
			value->as.boolean = false;
		} else {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		return HQ_ENTITY_OK;
	case HQ_ENTITY_VALUE_UINT:
		if (text[0] == '\0' || text[0] == '-' ||
		    isspace((unsigned char)text[0])) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		errno = 0;
		unsigned_value = strtoul(text, &end, 10);
		if (errno == ERANGE || end == text || *end != '\0' ||
		    unsigned_value > UINT32_MAX) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		value->as.uint_value = (uint32_t)unsigned_value;
		return HQ_ENTITY_OK;
	case HQ_ENTITY_VALUE_INT:
		if (text[0] == '\0' || isspace((unsigned char)text[0])) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		errno = 0;
		signed_value = strtol(text, &end, 10);
		if (errno == ERANGE || end == text || *end != '\0' ||
		    signed_value < INT32_MIN || signed_value > INT32_MAX) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		value->as.int_value = (int32_t)signed_value;
		return HQ_ENTITY_OK;
	case HQ_ENTITY_VALUE_FLOAT:
		if (text[0] == '\0' || isspace((unsigned char)text[0])) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		errno = 0;
		float_value = strtof(text, &end);
		if (errno == ERANGE || end == text || *end != '\0' ||
		    !isfinite(float_value)) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		value->as.float_value = float_value;
		return HQ_ENTITY_OK;
	case HQ_ENTITY_VALUE_STRING:
	case HQ_ENTITY_VALUE_ENUM:
		value->as.string = text;
		return HQ_ENTITY_OK;
	case HQ_ENTITY_VALUE_NONE:
	default:
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
}

static hq_entity_status_t hq_entity_configure(
	hq_entity_t *dev, const hq_entity_value_t *params, size_t count,
	hq_entity_command_result_t *result)
{
	const hq_entity_value_t *entity_value = NULL;
	const hq_entity_value_t *id_value = NULL;
	const hq_entity_value_t *new_value = NULL;
	const char *entity_id;
	hq_entity_field_ref_t ref;
	hq_entity_value_t parsed;
	hq_entity_status_t status;
	size_t index;

	if (params == NULL || count < 2u || count > 3u) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	for (index = 0; index < count; index++) {
		const hq_entity_value_t *input = &params[index];
		const hq_entity_value_t **destination;

		if (input->id == NULL || input->type != HQ_ENTITY_VALUE_STRING ||
		    input->as.string == NULL) {
			return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
						       "invalid_param");
		}
		if (strcmp(input->id, "entity") == 0) {
			destination = &entity_value;
		} else if (strcmp(input->id, "id") == 0) {
			destination = &id_value;
		} else if (strcmp(input->id, "value") == 0) {
			destination = &new_value;
		} else {
			return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
						       "invalid_param");
		}
		if (*destination != NULL) {
			return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
						       "invalid_param");
		}
		*destination = input;
	}
	if (id_value == NULL || new_value == NULL) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	entity_id = entity_value == NULL || entity_value->as.string[0] == '\0'
			    ? NULL
			    : entity_value->as.string;
	status = hq_entity_find_param(dev, entity_id, id_value->as.string, &ref);
	if (status != HQ_ENTITY_OK) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	status = hq_entity_parse_configure_value(ref.field, new_value->as.string,
						 &parsed);
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_param_set(dev, entity_id, id_value->as.string,
					     &parsed);
	}
	if (status == HQ_ENTITY_OK) {
		result->code = "ok";
		result->error = NULL;
		return HQ_ENTITY_OK;
	}
	if (status == HQ_ENTITY_ERR_STORE ||
	    status == HQ_ENTITY_ERR_INSUFFICIENT_STORAGE) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_REJECTED,
					       "rejected");
	}
	return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
				       "invalid_param");
}

static const hq_entity_field_desc_t hq_entity_game_params[] = {
	{ .id = "active", .type = HQ_ENTITY_VALUE_BOOL, .required = true },
};

static const hq_entity_command_desc_t hq_entity_game_command = {
	.id = "game",
	.wire_name = "game",
	.params = hq_entity_game_params,
	.param_count = 1u,
};

static hq_entity_status_t hq_entity_game(hq_entity_t *dev,
					 const hq_entity_value_t *params,
					 size_t count,
					 hq_entity_command_result_t *result)
{
	hq_entity_handler_slot_t *slot;

	if ((count > 0u && params == NULL) ||
	    !hq_entity_valid_params(&hq_entity_game_command, params, count)) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	slot = hq_entity_find_handler_slot(dev, NULL);
	if (slot != NULL && slot->fn != NULL) {
		result->code = "ok";
		if (slot->fn(dev, NULL, &hq_entity_game_command, params, count,
			     result, slot->user) != HQ_ENTITY_OK) {
			result->code = "rejected";
			return HQ_ENTITY_ERR_REJECTED;
		}
	}
	dev->game_active = params[0].as.boolean;
	result->code = "ok";
	result->error = NULL;
	return HQ_ENTITY_OK;
}

/* Tells the state-change callback the current value of every state field. */
static void hq_entity_report_state(hq_entity_t *dev)
{
	size_t offset = 0;
	size_t entity_index;

	for (entity_index = 0; entity_index < dev->desc->entity_count;
	     entity_index++) {
		const hq_entity_desc_t *entity = &dev->desc->entities[entity_index];
		size_t field_index;

		for (field_index = 0; field_index < entity->state_count;
		     field_index++) {
			if (dev->on_state_change != NULL) {
				dev->on_state_change(
					dev, entity->id,
					entity->state[field_index].id,
					&dev->storage[offset + field_index],
					dev->on_state_change_user);
			}
		}
		offset += entity->state_count;
	}
}

static hq_entity_status_t hq_entity_reset_device(
	hq_entity_t *dev, size_t count, hq_entity_command_result_t *result)
{
	size_t index;

	if (count != 0u) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	/* Cleared first: a reset hook may move its output. */
	dev->failsafe = false;
	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		hq_entity_handler_slot_t *slot = &dev->handlers[index];

		if (slot->entity != NULL && slot->on_reset != NULL) {
			slot->on_reset(dev, slot->entity, slot->on_reset_user);
		}
	}
	hq_entity_report_state(dev);
	result->code = "ok";
	result->error = NULL;
	return HQ_ENTITY_OK;
}

/* Lookup, parameter validation and the fail-safe latch of one command. */
static hq_entity_status_t
hq_entity_validate_command(const hq_entity_t *dev, const char *wire_name,
			   const hq_entity_value_t *params, size_t count,
			   const hq_entity_desc_t **entity,
			   const hq_entity_command_desc_t **command,
			   hq_entity_command_result_t *result)
{
	if (!hq_entity_find_command(dev, wire_name, entity, command)) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_UNKNOWN_COMMAND,
					       "unknown_command");
	}
	if ((count > 0u && params == NULL) ||
	    !hq_entity_valid_params(*command, params, count)) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_INVALID_PARAM,
					       "invalid_param");
	}
	if (dev->failsafe && (*command)->drives_output) {
		return hq_entity_command_error(result, HQ_ENTITY_ERR_REJECTED,
					       "failsafe");
	}
	return HQ_ENTITY_OK;
}

hq_entity_status_t
hq_entity_check_command(const hq_entity_t *dev, const char *wire_name,
			const hq_entity_value_t *params, size_t count,
			hq_entity_command_result_t *result)
{
	const hq_entity_desc_t *entity;
	const hq_entity_command_desc_t *command;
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
	status = hq_entity_validate_command(dev, wire_name, params, count,
					    &entity, &command, result);
	if (status == HQ_ENTITY_OK) {
		result->code = "ok";
	}
	return status;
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
	if (strcmp(wire_name, "configure") == 0) {
		return hq_entity_configure(dev, params, count, result);
	}
	if (strcmp(wire_name, "game") == 0) {
		return hq_entity_game(dev, params, count, result);
	}
	if (strcmp(wire_name, "reset") == 0) {
		return hq_entity_reset_device(dev, count, result);
	}
	status = hq_entity_validate_command(dev, wire_name, params, count,
					    &entity, &command, result);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	slot = hq_entity_find_handler_slot(dev, entity);
	if (slot == NULL || slot->fn == NULL) {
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

hq_entity_status_t hq_entity_get_state(const hq_entity_t *dev,
				       const char *entity, const char *field,
				       hq_entity_value_t *value)
{
	hq_entity_field_ref_t ref;
	hq_entity_status_t status;

	if (value == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = hq_entity_find_field(dev, entity, field, &ref);
	if (status == HQ_ENTITY_OK) {
		*value = dev->storage[ref.index];
	}
	return status;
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
	status = hq_entity_find_field(dev, entity, field, &ref);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (ref.field->type != HQ_ENTITY_VALUE_STRING &&
	    ref.field->type != HQ_ENTITY_VALUE_ENUM) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	new_value.type = ref.field->type;
	new_value.as.string = value;
	if (!hq_entity_valid_stored(ref.field, &new_value)) {
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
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
