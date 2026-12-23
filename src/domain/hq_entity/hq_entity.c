#include "hq_entity.h"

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
