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
	/*
	 * Longest string value in bytes, without the terminator. 0 selects
	 * HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH for a state field or parameter and
	 * means no limit for a command parameter or event field.
	 */
	size_t max_length;
} hq_entity_field_desc_t;

typedef struct hq_entity_command_desc {
	const char *id;
	/* Entity commands use <entity>.<id>; device commands use plain <id>. */
	const char *wire_name;
	const char *description;
	const hq_entity_field_desc_t *params;
	size_t param_count;
	/* The command moves an output; it is rejected while fail-safe is latched. */
	bool drives_output;
} hq_entity_command_desc_t;

typedef struct hq_entity_event_desc {
	const char *id;
	const hq_entity_field_desc_t *data;
	size_t data_count;
} hq_entity_event_desc_t;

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
	/* Optional typed payloads, in the same order as events. */
	const hq_entity_event_desc_t *event_descriptions;
	size_t event_description_count;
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
	HQ_ENTITY_ERR_UNKNOWN_COMMAND = -6,
	HQ_ENTITY_ERR_INVALID_PARAM = -7,
	HQ_ENTITY_ERR_REJECTED = -8,
	HQ_ENTITY_ERR_STORE = -9,
} hq_entity_status_t;

/**
 * Command outcome for a transport adapter.  code is one of the static strings
 * "ok", "unknown_command", "invalid_param", "rejected" or "failsafe".  A
 * handler may set
 * error to a short lived string when it rejects a command; dispatch never
 * frees or modifies that string.
 */
typedef struct hq_entity_command_result {
	const char *code;
	const char *error;
} hq_entity_command_result_t;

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

/** Event callback, invoked synchronously by hq_entity_emit(). */
typedef void (*hq_entity_event_fn_t)(hq_entity_t *dev, const char *entity,
				     const char *event,
				     const hq_entity_value_t *data, size_t count,
				     void *user);

/**
 * Command callback.  entity is NULL for a device-level command.  The descriptor
 * and parameter array remain owned by the caller and are valid for the callback.
 * Return HQ_ENTITY_OK to accept the command or any other status to reject it.
 */
typedef hq_entity_status_t (*hq_entity_handler_fn_t)(
	hq_entity_t *dev, const hq_entity_desc_t *entity,
	const hq_entity_command_desc_t *command,
	const hq_entity_value_t *params, size_t count,
	hq_entity_command_result_t *result, void *user);

/** Parameter-change hook belonging to an entity or device handler slot. */
typedef void (*hq_entity_param_change_fn_t)(
	hq_entity_t *dev, const hq_entity_desc_t *entity,
	const hq_entity_field_desc_t *param,
	const hq_entity_value_t *value, void *user);

/** Fail-safe hook belonging to an entity handler slot. */
typedef void (*hq_entity_failsafe_fn_t)(hq_entity_t *dev,
					const hq_entity_desc_t *entity, void *user);

/** Reset hook belonging to an entity handler slot. */
typedef void (*hq_entity_reset_fn_t)(hq_entity_t *dev,
				     const hq_entity_desc_t *entity, void *user);

/**
 * Injected persistent parameter storage.  Keys are <entity>.<param> for an
 * entity parameter and <param> for a device parameter.  load returns
 * HQ_ENTITY_ERR_NOT_FOUND when key has no stored value.  On success it fills
 * value with the stored type and contents, which the runtime validates against
 * the contract.  A string loaded by the callback must stay valid only until the
 * next call of the store; the runtime copies it.
 */
typedef struct hq_entity_param_store {
	void *context;
	hq_entity_status_t (*load)(void *context, const char *key,
				   hq_entity_value_t *value);
	hq_entity_status_t (*save)(void *context, const char *key,
				   const hq_entity_value_t *value);
} hq_entity_param_store_t;

#define HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH 32u

/*
 * Array elements of hq_entity_init() storage that hold bytes of string data.
 * bytes is the sum of max_length + 1 over all string state fields and
 * parameters.
 */
#define HQ_ENTITY_STRING_SLOTS(bytes)                                          \
	(((bytes) + sizeof(hq_entity_value_t) - 1u) / sizeof(hq_entity_value_t))

#define HQ_ENTITY_MAX_HANDLERS 8u
/* Two contract-maximum 40-character IDs, a dot and the terminating null. */
#define HQ_ENTITY_PARAM_KEY_CAPACITY 82u

typedef struct hq_entity_handler_slot {
	const hq_entity_desc_t *entity;
	hq_entity_handler_fn_t fn;
	void *user;
	hq_entity_param_change_fn_t on_param_changed;
	void *on_param_changed_user;
	hq_entity_failsafe_fn_t on_failsafe;
	void *on_failsafe_user;
	hq_entity_reset_fn_t on_reset;
	void *on_reset_user;
} hq_entity_handler_slot_t;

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
	size_t parameter_count;
	hq_entity_param_store_t param_store;
	hq_entity_state_change_fn_t on_state_change;
	void *on_state_change_user;
	hq_entity_event_fn_t on_event;
	void *on_event_user;
	hq_entity_handler_slot_t handlers[HQ_ENTITY_MAX_HANDLERS];
	bool game_active;
	bool failsafe;
	bool initialized;
};

/**
 * Initialize a device from its contract descriptor.
 *
 * Storage is a caller-owned array of hq_entity_value_t.  It contains all state
 * fields in entity descriptor order, followed by device parameters and then
 * entity parameters in descriptor order, followed by the bytes of the string
 * values (HQ_ENTITY_STRING_SLOTS elements).  Capacity is the total number of
 * array elements, not the number of entities.  The runtime performs no
 * allocation and never writes beyond the required elements.  The
 * contract-generated STORAGE_COUNT constant sizes the array.
 *
 * Each value starts at its contract default.  A missing default means false,
 * zero, or an empty string.  The runtime owns string and enum values: a string
 * is copied into the storage and an enum value refers to the matching string of
 * the descriptor, so the caller's text may be released as soon as a call
 * returns.  A string pointer read from the runtime refers to the storage and
 * its content changes with the value.
 *
 * @return HQ_ENTITY_OK, HQ_ENTITY_ERR_INVALID_ARGUMENT or
 *         HQ_ENTITY_ERR_INSUFFICIENT_STORAGE.  A failed call leaves dev
 *         uninitialized.
 */
hq_entity_status_t hq_entity_init(hq_entity_t *dev,
				  const hq_entity_device_desc_t *desc,
				  hq_entity_value_t *storage,
				  size_t capacity);

/**
 * Attach persistent storage and load every available parameter.  The store is
 * copied into the runtime and its save callback is used by later calls to
 * hq_entity_param_set().  Missing values keep their current value.  A NULL load
 * callback only attaches the store for subsequent saves.  Invalid stored
 * values are rejected without replacing the current value; the others are
 * still loaded and the call returns HQ_ENTITY_ERR_INVALID_PARAM.  A store
 * failure stops the load with HQ_ENTITY_ERR_STORE.  Restored changes invoke
 * on_param_changed but are not saved again.
 */
hq_entity_status_t hq_entity_param_load(hq_entity_t *dev,
					const hq_entity_param_store_t *store);

/**
 * Set one device parameter (entity NULL) or entity parameter.  value->id is
 * optional, but must match param when present.  Types, numeric ranges, finite
 * floats, string lengths and enum domains are validated before storage or callbacks are
 * touched.  A real change is saved first, then committed and reported through
 * on_param_changed; an unchanged value does neither.  While fail-safe is
 * latched, a changed entity parameter then calls that entity's fail-safe hook
 * again, so the new value takes effect at once.
 */
hq_entity_status_t hq_entity_param_set(hq_entity_t *dev, const char *entity,
					const char *param,
					const hq_entity_value_t *value);

/**
 * hq_entity_param_set() without the save, for a caller that must not wait for
 * the store, such as a protocol callback. changed (may be NULL) tells whether
 * the value was replaced; the caller then calls hq_entity_param_save().
 */
hq_entity_status_t hq_entity_param_apply(hq_entity_t *dev, const char *entity,
					  const char *param,
					  const hq_entity_value_t *value,
					  bool *changed);

/**
 * Save the current value of a parameter. Without a save callback there is
 * nothing to do and the call succeeds; a failing store gives
 * HQ_ENTITY_ERR_STORE.
 */
hq_entity_status_t hq_entity_param_save(hq_entity_t *dev, const char *entity,
					 const char *param);

/** Get a parameter value.  On error, the output is not modified. */
hq_entity_status_t hq_entity_param_get(const hq_entity_t *dev,
					const char *entity, const char *param,
					hq_entity_value_t *value);

/** Register or clear the parameter-change hook for one entity or device. */
hq_entity_status_t hq_entity_on_param_changed(
	hq_entity_t *dev, const char *entity, hq_entity_param_change_fn_t fn,
	void *user);

/** Register or clear the fail-safe hook for one entity. */
hq_entity_status_t hq_entity_on_failsafe(hq_entity_t *dev, const char *entity,
					 hq_entity_failsafe_fn_t fn, void *user);

/**
 * Register or clear the reset hook for one entity.  The reset command calls it
 * after it has cleared the fail-safe latch.
 */
hq_entity_status_t hq_entity_on_reset(hq_entity_t *dev, const char *entity,
				      hq_entity_reset_fn_t fn, void *user);

/** Set whether the application considers the game active. */
hq_entity_status_t hq_entity_set_game_active(hq_entity_t *dev, bool active);

/**
 * Latch the device fail-safe flag and call every registered entity fail-safe
 * hook once.  Repeated calls while latched have no effect.  The application
 * decides when to call this, for example from its liveness timeout callback.
 */
hq_entity_status_t hq_entity_enter_failsafe(hq_entity_t *dev);

/**
 * Clear the device fail-safe latch without invoking entity hooks and without
 * changing any output or the game-active flag.  The reset command does this;
 * the application may also call it, for example when the controller heartbeat
 * returns while the game is still active.  Transport adapters do not.
 */
hq_entity_status_t hq_entity_clear_failsafe(hq_entity_t *dev);

/** Return the current device game-active and fail-safe flags. */
bool hq_entity_is_game_active(const hq_entity_t *dev);
bool hq_entity_is_failsafe(const hq_entity_t *dev);

/** Register fn and user, or clear the callback when fn is NULL. */
hq_entity_status_t hq_entity_on_state_change(hq_entity_t *dev,
					     hq_entity_state_change_fn_t fn,
					     void *user);

/** Register the device-wide event callback, or clear it when fn is NULL. */
hq_entity_status_t hq_entity_on_event(hq_entity_t *dev,
				      hq_entity_event_fn_t fn, void *user);

/**
 * Emit a declared entity event.  data may be NULL only when count is zero.
 * The callback is optional; a valid event succeeds when no callback is set.
 */
hq_entity_status_t hq_entity_emit(hq_entity_t *dev, const char *entity,
				  const char *event,
				  const hq_entity_value_t *data, size_t count);

/**
 * Register the handler for all commands of one entity.  entity NULL selects
 * device-level commands.  Registering again replaces the command handler; fn
 * NULL clears it without clearing a parameter-change hook.  At most
 * HQ_ENTITY_MAX_HANDLERS entity/device handler slots can be used at once.
 */
hq_entity_status_t hq_entity_register_handler(hq_entity_t *dev,
					      const char *entity,
					      hq_entity_handler_fn_t fn,
					      void *user);

/**
 * Validate and synchronously dispatch a command by its descriptor wire_name.
 * The device-wide configure command is handled internally: its string value is
 * converted to the selected parameter's declared type, validated and persisted;
 * it is not passed to a device command handler.
 *
 * The device-wide game and reset commands are handled internally too, with or
 * without a descriptor in the device table.  game takes the required bool
 * "active" and sets the game-active flag.  A registered device-level handler is
 * called first, so an application can forward the change; if it rejects, the
 * flag is not set by the runtime.  reset takes no parameters and is not passed
 * to a handler: it clears the fail-safe latch, calls every entity's reset hook
 * and then reports every state field through the state-change callback.
 *
 * While fail-safe is latched, a valid command whose descriptor has
 * drives_output set returns HQ_ENTITY_ERR_REJECTED with code "failsafe" and no
 * handler is called.
 *
 * For other commands, unknown or
 * duplicate parameters, missing required parameters, type mismatches,
 * out-of-range numbers and values outside an enum domain return
 * HQ_ENTITY_ERR_INVALID_PARAM without calling the handler.  An unknown wire name
 * returns HQ_ENTITY_ERR_UNKNOWN_COMMAND.  A missing handler or any non-OK handler
 * return produces HQ_ENTITY_ERR_REJECTED.  result is required and always receives
 * the corresponding static code string after command lookup begins.
 */
hq_entity_status_t hq_entity_dispatch(hq_entity_t *dev, const char *wire_name,
				      const hq_entity_value_t *params, size_t count,
				      hq_entity_command_result_t *result);

/**
 * Run the checks of hq_entity_dispatch() for a command of the descriptor
 * without calling its handler: lookup, parameter validation and the fail-safe
 * latch.  Returns the status and result code dispatch would return for them;
 * HQ_ENTITY_OK with "ok" does not promise that the handler accepts the command.
 * configure, game and reset are not checked the way dispatch checks them.  A
 * transport uses this to refuse a command it executes later.
 */
hq_entity_status_t
hq_entity_check_command(const hq_entity_t *dev, const char *wire_name,
			const hq_entity_value_t *params, size_t count,
			hq_entity_command_result_t *result);

/**
 * Set a typed state field.  The callback is invoked only if the new value is
 * different; string comparison is by content.  Invalid IDs, types and NULL
 * string values leave the state unchanged.  hq_entity_set_string() writes
 * STRING and ENUM fields; a string longer than the field's maximum or a value
 * outside the enum domain returns HQ_ENTITY_ERR_INVALID_PARAM.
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
 * A returned string is owned by the runtime and must not be freed or modified by
 * the getter's caller.
 */
hq_entity_status_t hq_entity_get_bool(const hq_entity_t *dev, const char *entity,
				      const char *field, bool *value);
hq_entity_status_t hq_entity_get_uint(const hq_entity_t *dev, const char *entity,
				      const char *field, uint32_t *value);
hq_entity_status_t hq_entity_get_int(const hq_entity_t *dev, const char *entity,
				     const char *field, int32_t *value);
hq_entity_status_t hq_entity_get_string(const hq_entity_t *dev, const char *entity,
					const char *field, const char **value);

/**
 * Get any typed state field, including FLOAT and ENUM values for which no
 * typed getter exists. The returned value and any string it points at remain
 * owned by the runtime. On error, the output is not modified.
 */
hq_entity_status_t hq_entity_get_state(const hq_entity_t *dev,
				       const char *entity, const char *field,
				       hq_entity_value_t *value);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_H */
