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

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_H */
