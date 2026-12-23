#ifndef HQ_ENTITY_H
#define HQ_ENTITY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum hq_entity_value_type {
	HQ_ENTITY_VALUE_NONE = 0,
	HQ_ENTITY_VALUE_BOOL,
	HQ_ENTITY_VALUE_UINT,
	HQ_ENTITY_VALUE_INT,
	HQ_ENTITY_VALUE_FLOAT,
	HQ_ENTITY_VALUE_STRING,
	HQ_ENTITY_VALUE_ENUM
};

typedef struct hq_entity_value {
	const char *id;
	enum hq_entity_value_type type;
	union {
		bool boolean;
		uint32_t uint_value;
		int32_t int_value;
		float float_value;
		const char *string;
	} as;
} hq_entity_value_t;

typedef struct hq_entity_field_desc {
	const char *id;
	enum hq_entity_value_type type;
	const char *unit;
	bool required;
	/* NONE in default_value, min or max means that the contract omits it. */
	hq_entity_value_t default_value;
	hq_entity_value_t min;
	hq_entity_value_t max;
	const char *const *enum_values;
	size_t enum_value_count;
} hq_entity_field_desc_t;

typedef struct hq_entity_command_desc {
	const char *id;
	/* Entity commands use <entity>.<id>; device commands use plain <id>. */
	const char *wire_name;
	const char *description;
	const hq_entity_field_desc_t *params;
	size_t param_count;
} hq_entity_command_desc_t;

typedef struct hq_entity_desc {
	const char *id;
	const char *name;
	const char *type;
	const hq_entity_field_desc_t *state;
	size_t state_count;
	const char *const *events;
	size_t event_count;
	const hq_entity_command_desc_t *commands;
	size_t command_count;
	const hq_entity_field_desc_t *parameters;
	size_t parameter_count;
} hq_entity_desc_t;

typedef struct hq_entity_device_desc {
	const char *id;
	const char *name;
	const hq_entity_desc_t *entities;
	size_t entity_count;
	/* Device-level commands and parameters; entity-owned ones stay below. */
	const hq_entity_command_desc_t *commands;
	size_t command_count;
	const hq_entity_field_desc_t *parameters;
	size_t parameter_count;
} hq_entity_device_desc_t;

/** Status codes returned by the entity runtime. */
typedef enum hq_entity_status {
	HQ_ENTITY_OK = 0,
	HQ_ENTITY_ERR_INVALID_ARGUMENT = -1,
	HQ_ENTITY_ERR_NOT_INITIALIZED = -2,
	HQ_ENTITY_ERR_NOT_FOUND = -3,
	HQ_ENTITY_ERR_TYPE_MISMATCH = -4,
	HQ_ENTITY_ERR_INSUFFICIENT_STORAGE = -5,
} hq_entity_status_t;

typedef struct hq_entity hq_entity_t;

/**
 * State-change callback, invoked synchronously after a setter commits a new
 * value.  The value pointer refers to the device storage and must be copied if
 * it is needed after the callback returns.
 */
typedef void (*hq_entity_state_change_fn_t)(hq_entity_t *dev,
					    const char *entity,
					    const char *field,
					    const hq_entity_value_t *value,
					    void *user);

/**
 * Entity runtime instance.  The caller allocates it; its fields are private.
 *
 * The runtime is not thread-safe.  One stepping task must serialize every call
 * for a device, including calls made by its callbacks.  No internal threads or
 * locks are created.
 */
struct hq_entity {
	const hq_entity_device_desc_t *desc;
	hq_entity_value_t *storage;
	size_t capacity;
	size_t state_count;
	hq_entity_state_change_fn_t on_state_change;
	void *on_state_change_user;
	bool initialized;
};

/**
 * Initialize a device from its contract descriptor.
 *
 * Storage is a caller-owned array of hq_entity_value_t in descriptor order:
 * all state fields of the first entity, then those of the second, and so on.
 * Capacity is the total number of array elements, not the number of entities.
 * The runtime performs no allocation and never writes beyond the required
 * fields.  Contract-generated STATE_COUNT constants can size the array.
 *
 * Each value starts at its contract default.  A missing default means false,
 * zero, or an empty string.  String values are pointer-based: default strings
 * must be static, and strings passed to hq_entity_set_string() must remain
 * valid until replaced or until the device is reinitialized.
 *
 * @return HQ_ENTITY_OK, HQ_ENTITY_ERR_INVALID_ARGUMENT or
 *         HQ_ENTITY_ERR_INSUFFICIENT_STORAGE.  A failed call leaves dev
 *         uninitialized.
 */
hq_entity_status_t hq_entity_init(hq_entity_t *dev,
				  const hq_entity_device_desc_t *desc,
				  hq_entity_value_t *storage,
				  size_t capacity);

/** Register fn and user, or clear the callback when fn is NULL. */
hq_entity_status_t hq_entity_on_state_change(hq_entity_t *dev,
					     hq_entity_state_change_fn_t fn,
					     void *user);

/**
 * Set a typed state field.  The callback is invoked only if the new value is
 * different; string comparison is by content.  Invalid IDs, types and NULL
 * string values leave the state unchanged.
 */
hq_entity_status_t hq_entity_set_bool(hq_entity_t *dev, const char *entity,
				      const char *field, bool value);
hq_entity_status_t hq_entity_set_uint(hq_entity_t *dev, const char *entity,
				      const char *field, uint32_t value);
hq_entity_status_t hq_entity_set_int(hq_entity_t *dev, const char *entity,
				     const char *field, int32_t value);
hq_entity_status_t hq_entity_set_string(hq_entity_t *dev, const char *entity,
					const char *field, const char *value);

/**
 * Get a typed state field into value.  On error, the output is not modified.
 * A returned string remains owned by the runtime storage or its original
 * caller and must not be freed or modified by the getter's caller.
 */
hq_entity_status_t hq_entity_get_bool(const hq_entity_t *dev, const char *entity,
				      const char *field, bool *value);
hq_entity_status_t hq_entity_get_uint(const hq_entity_t *dev, const char *entity,
				      const char *field, uint32_t *value);
hq_entity_status_t hq_entity_get_int(const hq_entity_t *dev, const char *entity,
				     const char *field, int32_t *value);
hq_entity_status_t hq_entity_get_string(const hq_entity_t *dev, const char *entity,
					const char *field, const char **value);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_H */
