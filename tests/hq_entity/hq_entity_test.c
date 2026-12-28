#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hq_entity.h"
#include "unity.h"

enum {
	TEST_STATE_COUNT = 6,
	TEST_STRING_BYTES = 2 * (HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH + 1),
};

#define TEST_VALUE_CAPACITY                                                    \
	(TEST_STATE_COUNT + HQ_ENTITY_STRING_SLOTS(TEST_STRING_BYTES))
#define TEST_STORAGE_CAPACITY (TEST_VALUE_CAPACITY + 1)

static const hq_entity_field_desc_t lamp_state[] = {
	{
		.id = "on",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = {
			.type = HQ_ENTITY_VALUE_BOOL,
			.as.boolean = false,
		},
	},
	{
		.id = "level",
		.type = HQ_ENTITY_VALUE_UINT,
		.default_value = {
			.type = HQ_ENTITY_VALUE_UINT,
			.as.uint_value = 25u,
		},
	},
	{
		.id = "offset",
		.type = HQ_ENTITY_VALUE_INT,
		.default_value = {
			.type = HQ_ENTITY_VALUE_INT,
			.as.int_value = -7,
		},
	},
	{
		.id = "color",
		.type = HQ_ENTITY_VALUE_STRING,
		.default_value = {
			.type = HQ_ENTITY_VALUE_STRING,
			.as.string = "red",
		},
	},
};

static const hq_entity_field_desc_t meter_state[] = {
	{
		.id = "count",
		.type = HQ_ENTITY_VALUE_UINT,
	},
	{
		.id = "label",
		.type = HQ_ENTITY_VALUE_STRING,
	},
};

static const char *const lamp_events[] = { "changed", "alarm" };

static const char *const lamp_modes[] = { "auto", "manual" };

static const hq_entity_field_desc_t lamp_set_params[] = {
	{
		.id = "on",
		.type = HQ_ENTITY_VALUE_BOOL,
		.required = true,
	},
	{
		.id = "level",
		.type = HQ_ENTITY_VALUE_UINT,
		.min = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 0u },
		.max = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 100u },
	},
	{
		.id = "offset",
		.type = HQ_ENTITY_VALUE_INT,
		.min = { .type = HQ_ENTITY_VALUE_INT, .as.int_value = -10 },
		.max = { .type = HQ_ENTITY_VALUE_INT, .as.int_value = 10 },
	},
	{
		.id = "ratio",
		.type = HQ_ENTITY_VALUE_FLOAT,
		.min = { .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 0.0f },
		.max = { .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 1.0f },
	},
	{
		.id = "color",
		.type = HQ_ENTITY_VALUE_STRING,
	},
	{
		.id = "mode",
		.type = HQ_ENTITY_VALUE_ENUM,
		.enum_values = lamp_modes,
		.enum_value_count = sizeof(lamp_modes) / sizeof(lamp_modes[0]),
	},
};

static const hq_entity_command_desc_t lamp_commands[] = {
	{
		.id = "set",
		.wire_name = "lamp.set",
		.drives_output = true,
		.params = lamp_set_params,
		.param_count = sizeof(lamp_set_params) / sizeof(lamp_set_params[0]),
	},
	{
		.id = "pulse",
		.wire_name = "lamp.pulse",
		.drives_output = true,
	},
};

static const hq_entity_command_desc_t device_commands[] = {
	{
		.id = "identify",
		.wire_name = "identify",
	},
};

static const hq_entity_desc_t entities[] = {
	{
		.id = "lamp",
		.name = "Lamp",
		.type = "output",
		.state = lamp_state,
		.state_count = sizeof(lamp_state) / sizeof(lamp_state[0]),
		.events = lamp_events,
		.event_count = sizeof(lamp_events) / sizeof(lamp_events[0]),
		.commands = lamp_commands,
		.command_count = sizeof(lamp_commands) / sizeof(lamp_commands[0]),
	},
	{
		.id = "meter",
		.name = "Meter",
		.type = "sensor",
		.state = meter_state,
		.state_count = sizeof(meter_state) / sizeof(meter_state[0]),
	},
};

static const hq_entity_device_desc_t device_desc = {
	.id = "demo",
	.name = "Demo device",
	.entities = entities,
	.entity_count = sizeof(entities) / sizeof(entities[0]),
	.commands = device_commands,
	.command_count = sizeof(device_commands) / sizeof(device_commands[0]),
};

static const hq_entity_field_desc_t parameter_state[] = {
	{
		.id = "on",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = { .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = false },
	},
};

static const char *const parameter_modes[] = { "off", "on", "hold" };

static const hq_entity_field_desc_t lamp_parameters[] = {
	{
		.id = "invert",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = { .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = false },
	},
	{
		.id = "debounce_ms",
		.type = HQ_ENTITY_VALUE_UINT,
		.default_value = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 50u },
		.min = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 0u },
		.max = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 5000u },
	},
	{
		.id = "offset",
		.type = HQ_ENTITY_VALUE_INT,
		.default_value = { .type = HQ_ENTITY_VALUE_INT, .as.int_value = -7 },
		.min = { .type = HQ_ENTITY_VALUE_INT, .as.int_value = -10 },
		.max = { .type = HQ_ENTITY_VALUE_INT, .as.int_value = 10 },
	},
	{
		.id = "ratio",
		.type = HQ_ENTITY_VALUE_FLOAT,
		.default_value = { .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 0.5f },
		.min = { .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 0.0f },
		.max = { .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 1.0f },
	},
	{
		.id = "mode",
		.type = HQ_ENTITY_VALUE_ENUM,
		.default_value = { .type = HQ_ENTITY_VALUE_ENUM, .as.string = "off" },
		.enum_values = parameter_modes,
		.enum_value_count = sizeof(parameter_modes) / sizeof(parameter_modes[0]),
	},
	{
		.id = "label",
		.type = HQ_ENTITY_VALUE_STRING,
		.default_value = { .type = HQ_ENTITY_VALUE_STRING, .as.string = "lamp" },
	},
};

static const hq_entity_field_desc_t device_parameters[] = {
	{
		.id = "enabled",
		.type = HQ_ENTITY_VALUE_BOOL,
		.default_value = { .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
	},
};

static const hq_entity_field_desc_t configure_params[] = {
	{ .id = "entity", .type = HQ_ENTITY_VALUE_STRING },
	{ .id = "id", .type = HQ_ENTITY_VALUE_STRING, .required = true },
	{ .id = "value", .type = HQ_ENTITY_VALUE_STRING, .required = true },
};

static const hq_entity_command_desc_t parameter_device_commands[] = {
	{
		.id = "configure",
		.wire_name = "configure",
		.params = configure_params,
		.param_count = sizeof(configure_params) / sizeof(configure_params[0]),
	},
};

static const hq_entity_desc_t parameter_entities[] = {
	{
		.id = "lamp",
		.name = "Lamp",
		.type = "output",
		.state = parameter_state,
		.state_count = sizeof(parameter_state) / sizeof(parameter_state[0]),
		.parameters = lamp_parameters,
		.parameter_count = sizeof(lamp_parameters) / sizeof(lamp_parameters[0]),
	},
};

static const hq_entity_device_desc_t parameter_device_desc = {
	.id = "parameter_demo",
	.name = "Parameter demo",
	.entities = parameter_entities,
	.entity_count = sizeof(parameter_entities) / sizeof(parameter_entities[0]),
	.commands = parameter_device_commands,
	.command_count = sizeof(parameter_device_commands) /
			 sizeof(parameter_device_commands[0]),
	.parameters = device_parameters,
	.parameter_count = sizeof(device_parameters) / sizeof(device_parameters[0]),
};

/* The only string field is the parameter lamp.label. */
#define TEST_PARAM_STORAGE_COUNT                                               \
	(sizeof(parameter_state) / sizeof(parameter_state[0]) +                  \
	 sizeof(device_parameters) / sizeof(device_parameters[0]) +              \
	 sizeof(lamp_parameters) / sizeof(lamp_parameters[0]) +                  \
	 HQ_ENTITY_STRING_SLOTS(HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH + 1u))

typedef struct {
	unsigned calls;
	hq_entity_t *dev;
	const char *entity;
	const char *field;
	hq_entity_value_t value;
} change_recorder_t;

static void record_change(hq_entity_t *dev, const char *entity, const char *field,
			  const hq_entity_value_t *value, void *user)
{
	change_recorder_t *recorder = (change_recorder_t *)user;

	recorder->calls++;
	recorder->dev = dev;
	recorder->entity = entity;
	recorder->field = field;
	recorder->value = *value;
}

typedef struct {
	unsigned calls;
	hq_entity_t *dev;
	const hq_entity_desc_t *entity;
	const hq_entity_field_desc_t *param;
	hq_entity_value_t value;
} param_change_recorder_t;

static void record_param_change(hq_entity_t *dev,
				const hq_entity_desc_t *entity,
				const hq_entity_field_desc_t *param,
				const hq_entity_value_t *value, void *user)
{
	param_change_recorder_t *recorder = (param_change_recorder_t *)user;

	recorder->calls++;
	recorder->dev = dev;
	recorder->entity = entity;
	recorder->param = param;
	recorder->value = *value;
}

typedef struct {
	unsigned calls;
	hq_entity_t *dev;
	const char *entity;
	const char *event;
	size_t count;
	hq_entity_value_t data[2];
} event_recorder_t;

static void record_event(hq_entity_t *dev, const char *entity, const char *event,
			 const hq_entity_value_t *data, size_t count, void *user)
{
	event_recorder_t *recorder = (event_recorder_t *)user;

	recorder->calls++;
	recorder->dev = dev;
	recorder->entity = entity;
	recorder->event = event;
	recorder->count = count;
	if (count > 0u && count <= 2u) {
		memcpy(recorder->data, data, count * sizeof(data[0]));
	}
}

typedef struct {
	unsigned calls;
	hq_entity_t *dev;
	const hq_entity_desc_t *entity;
	const hq_entity_command_desc_t *command;
	size_t count;
	hq_entity_value_t params[6];
	hq_entity_status_t status;
	const char *error;
} command_recorder_t;

static hq_entity_status_t record_command(hq_entity_t *dev,
					 const hq_entity_desc_t *entity,
					 const hq_entity_command_desc_t *command,
					 const hq_entity_value_t *params, size_t count,
					 hq_entity_command_result_t *result, void *user)
{
	command_recorder_t *recorder = (command_recorder_t *)user;

	recorder->calls++;
	recorder->dev = dev;
	recorder->entity = entity;
	recorder->command = command;
	recorder->count = count;
	if (count > 0u && count <= 6u) {
		memcpy(recorder->params, params, count * sizeof(params[0]));
	}
	if (recorder->status != HQ_ENTITY_OK && recorder->error != NULL) {
		result->error = recorder->error;
	}
	return recorder->status;
}

enum {
	MEMORY_STORE_CAPACITY = 8,
	MEMORY_STRING_CAPACITY = 64,
};

typedef struct {
	bool used;
	char key[HQ_ENTITY_PARAM_KEY_CAPACITY];
	hq_entity_value_t value;
	char string[MEMORY_STRING_CAPACITY];
} memory_entry_t;

typedef struct {
	memory_entry_t entries[MEMORY_STORE_CAPACITY];
	unsigned loads;
	unsigned saves;
} memory_store_t;

static memory_entry_t *memory_find(memory_store_t *memory, const char *key)
{
	size_t index;

	for (index = 0; index < MEMORY_STORE_CAPACITY; index++) {
		if (memory->entries[index].used &&
		    strcmp(memory->entries[index].key, key) == 0) {
			return &memory->entries[index];
		}
	}
	return NULL;
}

static hq_entity_status_t memory_load(void *context, const char *key,
				      hq_entity_value_t *value)
{
	memory_store_t *memory = (memory_store_t *)context;
	memory_entry_t *entry;

	memory->loads++;
	entry = memory_find(memory, key);
	if (entry == NULL) {
		return HQ_ENTITY_ERR_NOT_FOUND;
	}
	*value = entry->value;
	return HQ_ENTITY_OK;
}

static hq_entity_status_t memory_save(void *context, const char *key,
				      const hq_entity_value_t *value)
{
	memory_store_t *memory = (memory_store_t *)context;
	memory_entry_t *entry;
	size_t key_length = strlen(key);
	size_t string_length = 0;
	size_t index;

	memory->saves++;
	if (key_length >= HQ_ENTITY_PARAM_KEY_CAPACITY) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (value->type == HQ_ENTITY_VALUE_STRING ||
	    value->type == HQ_ENTITY_VALUE_ENUM) {
		string_length = strlen(value->as.string);
		if (string_length >= MEMORY_STRING_CAPACITY) {
			return HQ_ENTITY_ERR_INVALID_ARGUMENT;
		}
	}
	entry = memory_find(memory, key);
	if (entry == NULL) {
		for (index = 0; index < MEMORY_STORE_CAPACITY; index++) {
			if (!memory->entries[index].used) {
				entry = &memory->entries[index];
				break;
			}
		}
	}
	if (entry == NULL) {
		return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
	}
	memset(entry, 0, sizeof(*entry));
	entry->used = true;
	memcpy(entry->key, key, key_length + 1u);
	entry->value = *value;
	if (value->type == HQ_ENTITY_VALUE_STRING ||
	    value->type == HQ_ENTITY_VALUE_ENUM) {
		memcpy(entry->string, value->as.string, string_length + 1u);
		entry->value.as.string = entry->string;
	}
	return HQ_ENTITY_OK;
}

static hq_entity_status_t init_parameter_device(
	hq_entity_t *dev, hq_entity_value_t *storage,
	const hq_entity_param_store_t *store)
{
	hq_entity_status_t status = hq_entity_init(dev, &parameter_device_desc,
						  storage, TEST_PARAM_STORAGE_COUNT);

	if (status == HQ_ENTITY_OK) {
		status = hq_entity_param_load(dev, store);
	}
	return status;
}

static hq_entity_status_t dispatch_configure(
	hq_entity_t *dev, const char *entity, const char *id, const char *text,
	hq_entity_command_result_t *result)
{
	hq_entity_value_t params[3];
	size_t count = 0;

	memset(params, 0, sizeof(params));
	if (entity != NULL) {
		params[count].id = "entity";
		params[count].type = HQ_ENTITY_VALUE_STRING;
		params[count].as.string = entity;
		count++;
	}
	params[count].id = "id";
	params[count].type = HQ_ENTITY_VALUE_STRING;
	params[count].as.string = id;
	count++;
	params[count].id = "value";
	params[count].type = HQ_ENTITY_VALUE_STRING;
	params[count].as.string = text;
	count++;
	return hq_entity_dispatch(dev, "configure", params, count, result);
}

static hq_entity_status_t init_device(hq_entity_t *dev,
				      hq_entity_value_t *storage,
				      size_t capacity)
{
	return hq_entity_init(dev, &device_desc, storage, capacity);
}

typedef struct {
	unsigned calls;
	hq_entity_t *dev;
	const hq_entity_desc_t *entity;
	bool flag_during_call;
} failsafe_recorder_t;

static void record_failsafe(hq_entity_t *dev, const hq_entity_desc_t *entity,
			    void *user)
{
	failsafe_recorder_t *recorder = (failsafe_recorder_t *)user;

	recorder->calls++;
	recorder->dev = dev;
	recorder->entity = entity;
	recorder->flag_during_call = hq_entity_is_failsafe(dev);
}

static void test_game_active_and_failsafe(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	failsafe_recorder_t lamp_recorder = { 0 };
	failsafe_recorder_t meter_recorder = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&dev));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_game_active(&dev, true));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&dev));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_game_active(&dev, false));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&dev));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_failsafe(&dev, "lamp", record_failsafe,
						    &lamp_recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_failsafe(&dev, "meter", record_failsafe,
						    &meter_recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&dev));
	TEST_ASSERT_EQUAL_UINT(1u, lamp_recorder.calls);
	TEST_ASSERT_EQUAL_UINT(1u, meter_recorder.calls);
	TEST_ASSERT_EQUAL_PTR(&dev, lamp_recorder.dev);
	TEST_ASSERT_EQUAL_PTR(&dev, meter_recorder.dev);
	TEST_ASSERT_EQUAL_STRING("lamp", lamp_recorder.entity->id);
	TEST_ASSERT_EQUAL_STRING("meter", meter_recorder.entity->id);
	TEST_ASSERT_TRUE(lamp_recorder.flag_during_call);
	TEST_ASSERT_TRUE(meter_recorder.flag_during_call);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));
	TEST_ASSERT_EQUAL_UINT(1u, lamp_recorder.calls);
	TEST_ASSERT_EQUAL_UINT(1u, meter_recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_clear_failsafe(&dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&dev));
	TEST_ASSERT_EQUAL_UINT(1u, lamp_recorder.calls);
	TEST_ASSERT_EQUAL_UINT(1u, meter_recorder.calls);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&dev));
	TEST_ASSERT_EQUAL_UINT(2u, lamp_recorder.calls);
	TEST_ASSERT_EQUAL_UINT(2u, meter_recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_clear_failsafe(&dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&dev));
}

static hq_entity_status_t dispatch_game(hq_entity_t *dev, bool active,
					hq_entity_command_result_t *result)
{
	hq_entity_value_t param = {
		.id = "active",
		.type = HQ_ENTITY_VALUE_BOOL,
		.as.boolean = active,
	};

	return hq_entity_dispatch(dev, "game", &param, 1u, result);
}

static void test_game_command_sets_the_flag_and_keeps_the_latch(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	hq_entity_command_result_t result = { 0 };
	hq_entity_value_t wrong = {
		.id = "active",
		.type = HQ_ENTITY_VALUE_UINT,
		.as.uint_value = 1u,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, dispatch_game(&dev, true, &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&dev));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&dev));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, dispatch_game(&dev, false, &result));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&dev));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_dispatch(&dev, "game", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_STRING("invalid_param", result.code);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_dispatch(&dev, "game", &wrong, 1u, &result));
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&dev));
}

static void test_game_command_is_offered_to_the_device_handler_first(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, NULL, record_command,
							 &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, dispatch_game(&dev, true, &result));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_STRING("game", recorder.command->wire_name);
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&dev));

	recorder.status = HQ_ENTITY_ERR_REJECTED;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_REJECTED,
			      dispatch_game(&dev, false, &result));
	TEST_ASSERT_EQUAL_STRING("rejected", result.code);
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&dev));
}

typedef struct {
	failsafe_recorder_t reset;
	unsigned state_reports;
} reset_recorder_t;

static void count_state_report(hq_entity_t *dev, const char *entity,
			       const char *field,
			       const hq_entity_value_t *value, void *user)
{
	reset_recorder_t *recorder = user;

	(void)dev;
	(void)entity;
	(void)field;
	(void)value;
	recorder->state_reports++;
}

static void test_reset_clears_the_latch_calls_hooks_and_reports_state(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	failsafe_recorder_t failsafe = { 0 };
	reset_recorder_t recorder = { 0 };
	command_recorder_t handler = { 0 };
	hq_entity_command_result_t result = { 0 };
	hq_entity_value_t unexpected = {
		.id = "active",
		.type = HQ_ENTITY_VALUE_BOOL,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, NULL, record_command,
							 &handler));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_reset(&dev, "meter", record_failsafe,
						 &recorder.reset));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_failsafe(&dev, "lamp", record_failsafe,
						    &failsafe));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_state_change(&dev, count_state_report,
							&recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_game_active(&dev, true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_dispatch(&dev, "reset", &unexpected, 1u,
						 &result));
	TEST_ASSERT_TRUE(hq_entity_is_failsafe(&dev));

	/* Clearing by the application calls no hook. */
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_clear_failsafe(&dev));
	TEST_ASSERT_EQUAL_UINT(0u, recorder.reset.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "reset", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&dev));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&dev));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.reset.calls);
	TEST_ASSERT_EQUAL_STRING("meter", recorder.reset.entity->id);
	TEST_ASSERT_FALSE(recorder.reset.flag_during_call);
	TEST_ASSERT_EQUAL_UINT(2u, failsafe.calls);
	TEST_ASSERT_EQUAL_UINT(TEST_STATE_COUNT, recorder.state_reports);
	TEST_ASSERT_EQUAL_UINT(0u, handler.calls);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_reset(&dev, "meter", NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "reset", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.reset.calls);
}

static void test_latch_rejects_commands_that_drive_an_output(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t lamp = { 0 };
	command_recorder_t device = { 0 };
	hq_entity_command_result_t result = { 0 };
	hq_entity_value_t on = {
		.id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true,
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "lamp", record_command,
							 &lamp));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, NULL, record_command,
							 &device));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_REJECTED,
			      hq_entity_dispatch(&dev, "lamp.set", &on, 1u, &result));
	TEST_ASSERT_EQUAL_STRING("failsafe", result.code);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_REJECTED,
			      hq_entity_dispatch(&dev, "lamp.pulse", NULL, 0u,
						 &result));
	TEST_ASSERT_EQUAL_STRING("failsafe", result.code);
	TEST_ASSERT_EQUAL_UINT(0u, lamp.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "identify", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_UINT(1u, device.calls);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "reset", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "lamp.set", &on, 1u, &result));
	TEST_ASSERT_EQUAL_UINT(1u, lamp.calls);
}

typedef struct {
	char order[8];
	size_t length;
} hook_order_t;

static void record_param_hook(hq_entity_t *dev, const hq_entity_desc_t *entity,
			      const hq_entity_field_desc_t *param,
			      const hq_entity_value_t *value, void *user)
{
	hook_order_t *order = user;

	(void)dev;
	(void)entity;
	(void)param;
	(void)value;
	order->order[order->length++] = 'p';
}

static void record_failsafe_hook(hq_entity_t *dev,
				 const hq_entity_desc_t *entity, void *user)
{
	hook_order_t *order = user;

	(void)dev;
	(void)entity;
	order->order[order->length++] = 'f';
}

static void test_configure_while_latched_reapplies_the_failsafe_hook(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_PARAM_STORAGE_COUNT];
	hook_order_t order = { 0 };
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &parameter_device_desc, storage,
					     TEST_PARAM_STORAGE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_param_changed(&dev, "lamp",
							 record_param_hook,
							 &order));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_failsafe(&dev, "lamp",
						    record_failsafe_hook, &order));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "mode", "on",
						 &result));
	TEST_ASSERT_EQUAL_STRING("p", order.order);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK, hq_entity_enter_failsafe(&dev));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "mode", "hold",
						 &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
	TEST_ASSERT_EQUAL_STRING("pfpf", order.order);

	/* An unchanged value reaches neither hook. */
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "mode", "hold",
						 &result));
	TEST_ASSERT_EQUAL_STRING("pfpf", order.order);
}

static void test_defaults_and_caller_storage_layout(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_STORAGE_CAPACITY];
	hq_entity_value_t sentinel;
	bool bool_value = true;
	uint32_t uint_value = 99u;
	int32_t int_value = 0;
	const char *string_value = NULL;

	memset(storage, 0, sizeof(storage));
	memset(&sentinel, 0, sizeof(sentinel));
	sentinel.id = "sentinel";
	sentinel.type = HQ_ENTITY_VALUE_UINT;
	sentinel.as.uint_value = 0xA5A5A5A5u;
	storage[TEST_VALUE_CAPACITY] = sentinel;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STORAGE_CAPACITY));
	TEST_ASSERT_EQUAL_UINT(TEST_STATE_COUNT, dev.state_count);
	TEST_ASSERT_EQUAL_STRING("on", storage[0].id);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_BOOL, storage[0].type);
	TEST_ASSERT_EQUAL_STRING("count", storage[4].id);
	TEST_ASSERT_EQUAL_STRING("sentinel", storage[TEST_VALUE_CAPACITY].id);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_UINT, storage[TEST_VALUE_CAPACITY].type);
	TEST_ASSERT_EQUAL_UINT32(0xA5A5A5A5u, storage[TEST_VALUE_CAPACITY].as.uint_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&dev, "lamp", "on", &bool_value));
	TEST_ASSERT_FALSE(bool_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_uint(&dev, "lamp", "level", &uint_value));
	TEST_ASSERT_EQUAL_UINT32(25u, uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_int(&dev, "lamp", "offset", &int_value));
	TEST_ASSERT_EQUAL_INT32(-7, int_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "lamp", "color", &string_value));
	TEST_ASSERT_EQUAL_STRING("red", string_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_uint(&dev, "meter", "count", &uint_value));
	TEST_ASSERT_EQUAL_UINT32(0u, uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "meter", "label", &string_value));
	TEST_ASSERT_EQUAL_STRING("", string_value);
}

static void test_typed_setters_and_getters(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	bool bool_value = false;
	uint32_t uint_value = 0u;
	int32_t int_value = 0;
	const char *string_value = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_bool(&dev, "lamp", "on", true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_uint(&dev, "lamp", "level", 80u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_int(&dev, "lamp", "offset", -42));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&dev, "lamp", "color", "blue"));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_bool(&dev, "lamp", "on", &bool_value));
	TEST_ASSERT_TRUE(bool_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_uint(&dev, "lamp", "level", &uint_value));
	TEST_ASSERT_EQUAL_UINT32(80u, uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_int(&dev, "lamp", "offset", &int_value));
	TEST_ASSERT_EQUAL_INT32(-42, int_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "lamp", "color", &string_value));
	TEST_ASSERT_EQUAL_STRING("blue", string_value);
}

static void test_callback_only_for_real_changes(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	change_recorder_t recorder = { 0 };
	char same_red[] = "red";

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_state_change(&dev, record_change, &recorder));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_bool(&dev, "lamp", "on", false));
	TEST_ASSERT_EQUAL_UINT(0u, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_bool(&dev, "lamp", "on", true));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_PTR(&dev, recorder.dev);
	TEST_ASSERT_EQUAL_STRING("lamp", recorder.entity);
	TEST_ASSERT_EQUAL_STRING("on", recorder.field);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_BOOL, recorder.value.type);
	TEST_ASSERT_TRUE(recorder.value.as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_bool(&dev, "lamp", "on", true));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_uint(&dev, "lamp", "level", 25u));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_uint(&dev, "lamp", "level", 26u));
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);
	TEST_ASSERT_EQUAL_UINT32(26u, recorder.value.as.uint_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_int(&dev, "lamp", "offset", -7));
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_int(&dev, "lamp", "offset", -8));
	TEST_ASSERT_EQUAL_UINT(3u, recorder.calls);
	TEST_ASSERT_EQUAL_INT32(-8, recorder.value.as.int_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&dev, "lamp", "color", same_red));
	TEST_ASSERT_EQUAL_UINT(3u, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&dev, "lamp", "color", "blue"));
	TEST_ASSERT_EQUAL_UINT(4u, recorder.calls);
	TEST_ASSERT_EQUAL_STRING("color", recorder.field);
	TEST_ASSERT_EQUAL_STRING("blue", recorder.value.as.string);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_state_change(&dev, NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&dev, "lamp", "color", "green"));
	TEST_ASSERT_EQUAL_UINT(4u, recorder.calls);
}

static void test_invalid_ids_types_and_arguments(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	change_recorder_t recorder = { 0 };
	uint32_t uint_value = 1234u;
	bool bool_value = true;
	const char *string_value = "unchanged";

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_state_change(&dev, record_change, &recorder));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_set_bool(&dev, "missing", "on", true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_set_bool(&dev, "lamp", "missing", true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_set_bool(&dev, NULL, "on", true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_set_bool(&dev, "lamp", NULL, true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_TYPE_MISMATCH,
			      hq_entity_set_int(&dev, "lamp", "level", 3));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_set_string(&dev, "lamp", "color", NULL));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_TYPE_MISMATCH,
			      hq_entity_get_uint(&dev, "lamp", "on", &uint_value));
	TEST_ASSERT_EQUAL_UINT32(1234u, uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_get_bool(&dev, "lamp", "missing", &bool_value));
	TEST_ASSERT_TRUE(bool_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_get_string(&dev, "lamp", "color", NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_TYPE_MISMATCH,
			      hq_entity_get_string(&dev, "lamp", "on", &string_value));
	TEST_ASSERT_EQUAL_STRING("unchanged", string_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_uint(&dev, "lamp", "level", &uint_value));
	TEST_ASSERT_EQUAL_UINT32(25u, uint_value);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.calls);
}

static void test_initialization_validation(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	bool value;
	static const hq_entity_device_desc_t empty_desc = {
		.id = "empty",
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_init(NULL, &device_desc, storage,
					     TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_init(&dev, NULL, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_init(&dev, &device_desc, NULL, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INSUFFICIENT_STORAGE,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY - 1u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_INITIALIZED,
			      hq_entity_get_bool(&dev, "lamp", "on", &value));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_INITIALIZED,
			      hq_entity_set_bool(&dev, "lamp", "on", true));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_INITIALIZED,
			      hq_entity_on_state_change(&dev, record_change, NULL));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &empty_desc, NULL, 0u));
	TEST_ASSERT_EQUAL_UINT(0u, dev.state_count);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_set_bool(&dev, "lamp", "on", true));
}

static void assert_invalid_param(hq_entity_t *dev,
				 const hq_entity_value_t *params, size_t count,
				 const command_recorder_t *recorder)
{
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_dispatch(dev, "lamp.set", params, count,
						 &result));
	TEST_ASSERT_EQUAL_STRING("invalid_param", result.code);
	TEST_ASSERT_EQUAL_UINT(0u, recorder->calls);
}

static void test_event_emit_callback(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	event_recorder_t recorder = { 0 };
	hq_entity_value_t data[] = {
		{ .id = "level", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 42u },
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "lamp", "alarm", NULL, 0u));
	TEST_ASSERT_EQUAL_UINT(0u, recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_event(&dev, record_event, &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "lamp", "changed", data, 2u));
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_PTR(&dev, recorder.dev);
	TEST_ASSERT_EQUAL_STRING("lamp", recorder.entity);
	TEST_ASSERT_EQUAL_STRING("changed", recorder.event);
	TEST_ASSERT_EQUAL_UINT(2u, recorder.count);
	TEST_ASSERT_EQUAL_UINT32(42u, recorder.data[0].as.uint_value);
	TEST_ASSERT_TRUE(recorder.data[1].as.boolean);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "lamp", "alarm", NULL, 0u));
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);
	TEST_ASSERT_EQUAL_STRING("alarm", recorder.event);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_event(&dev, NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "lamp", "alarm", NULL, 0u));
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_emit(&dev, "lamp", "missing", NULL, 0u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_emit(&dev, "missing", "alarm", NULL, 0u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_emit(&dev, "lamp", "alarm", NULL, 1u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_emit(&dev, "lamp", NULL, NULL, 0u));
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);
}

static void test_dispatch_accepts_typed_params(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };
	hq_entity_value_t params[] = {
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
		{ .id = "level", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 100u },
		{ .id = "offset", .type = HQ_ENTITY_VALUE_INT, .as.int_value = -10 },
		{ .id = "ratio", .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 1.0f },
		{ .id = "color", .type = HQ_ENTITY_VALUE_STRING, .as.string = "blue" },
		{ .id = "mode", .type = HQ_ENTITY_VALUE_ENUM, .as.string = "manual" },
	};
	hq_entity_value_t required_only[] = {
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = false },
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "lamp", record_command,
							 &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "lamp.set", params, 6u, &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_PTR(&dev, recorder.dev);
	TEST_ASSERT_EQUAL_STRING("lamp", recorder.entity->id);
	TEST_ASSERT_EQUAL_STRING("set", recorder.command->id);
	TEST_ASSERT_EQUAL_UINT(6u, recorder.count);
	TEST_ASSERT_TRUE(recorder.params[0].as.boolean);
	TEST_ASSERT_EQUAL_UINT32(100u, recorder.params[1].as.uint_value);
	TEST_ASSERT_EQUAL_INT32(-10, recorder.params[2].as.int_value);
	TEST_ASSERT_EQUAL_FLOAT(1.0f, recorder.params[3].as.float_value);
	TEST_ASSERT_EQUAL_STRING("blue", recorder.params[4].as.string);
	TEST_ASSERT_EQUAL_STRING("manual", recorder.params[5].as.string);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "lamp.set", required_only, 1u,
						 &result));
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.count);
	TEST_ASSERT_FALSE(recorder.params[0].as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "lamp.pulse", NULL, 0u,
						 &result));
	TEST_ASSERT_EQUAL_UINT(3u, recorder.calls);
	TEST_ASSERT_EQUAL_STRING("pulse", recorder.command->id);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.count);
}

static void test_dispatch_unknown_command(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "lamp", record_command,
							 &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_UNKNOWN_COMMAND,
			      hq_entity_dispatch(&dev, "lamp.missing", NULL, 0u,
						 &result));
	TEST_ASSERT_EQUAL_STRING("unknown_command", result.code);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_UNKNOWN_COMMAND,
			      hq_entity_dispatch(&dev, "meter.set", NULL, 0u,
						 &result));
	TEST_ASSERT_EQUAL_STRING("unknown_command", result.code);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.calls);
}

static void test_dispatch_invalid_params(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t recorder = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "lamp", record_command,
							 &recorder));
	{
		hq_entity_value_t params[] = {
			{ .id = "level", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 20u },
		};
		assert_invalid_param(&dev, params, 1u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 1u },
		};
		assert_invalid_param(&dev, params, 1u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "extra", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = false },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "level", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 101u },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "offset", .type = HQ_ENTITY_VALUE_INT, .as.int_value = 11 },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "ratio", .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = NAN },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "ratio", .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 1.5f },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "mode", .type = HQ_ENTITY_VALUE_ENUM, .as.string = "other" },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	{
		hq_entity_value_t params[] = {
			{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
			{ .id = "color", .type = HQ_ENTITY_VALUE_STRING, .as.string = NULL },
		};
		assert_invalid_param(&dev, params, 2u, &recorder);
	}
	assert_invalid_param(&dev, NULL, 1u, &recorder);
}

static void test_dispatch_rejected(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };
	hq_entity_value_t params[] = {
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_REJECTED,
			      hq_entity_dispatch(&dev, "lamp.pulse", NULL, 0u,
						 &result));
	TEST_ASSERT_EQUAL_STRING("rejected", result.code);
	TEST_ASSERT_EQUAL_UINT(0u, recorder.calls);

	recorder.status = HQ_ENTITY_ERR_REJECTED;
	recorder.error = "interlock active";
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "lamp", record_command,
							 &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_REJECTED,
			      hq_entity_dispatch(&dev, "lamp.set", params, 1u, &result));
	TEST_ASSERT_EQUAL_STRING("rejected", result.code);
	TEST_ASSERT_EQUAL_STRING("interlock active", result.error);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
}

static void test_device_command_handler(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_VALUE_CAPACITY];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_VALUE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_NOT_FOUND,
			      hq_entity_register_handler(&dev, "missing", record_command,
							 &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, NULL, record_command,
							 &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_dispatch(&dev, "identify", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_PTR(NULL, recorder.entity);
	TEST_ASSERT_EQUAL_STRING("identify", recorder.command->wire_name);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, NULL, NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_REJECTED,
			      hq_entity_dispatch(&dev, "identify", NULL, 0u, &result));
	TEST_ASSERT_EQUAL_STRING("rejected", result.code);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
}

static void test_param_defaults_set_reload_and_invalid(void)
{
	hq_entity_t dev;
	hq_entity_t reloaded;
	hq_entity_value_t storage[TEST_PARAM_STORAGE_COUNT];
	hq_entity_value_t reload_storage[TEST_PARAM_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };
	memory_store_t memory = { 0 };
	hq_entity_param_store_t store = {
		.context = &memory,
		.load = memory_load,
		.save = memory_save,
	};
	param_change_recorder_t recorder = { 0 };
	memory_entry_t *stored;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_parameter_device(&dev, storage, &store));
	TEST_ASSERT_EQUAL_UINT(1u, dev.state_count);
	TEST_ASSERT_EQUAL_UINT(7u, dev.parameter_count);
	TEST_ASSERT_EQUAL_UINT(7u, memory.loads);
	TEST_ASSERT_EQUAL_UINT(0u, memory.saves);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_UINT, value.type);
	TEST_ASSERT_EQUAL_UINT32(50u, value.as.uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, NULL, "enabled", &value));
	TEST_ASSERT_TRUE(value.as.boolean);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_param_changed(&dev, "lamp",
							 record_param_change, &recorder));
	value.id = NULL;
	value.type = HQ_ENTITY_VALUE_UINT;
	value.as.uint_value = 125u;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_set(&dev, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_PTR(&dev, recorder.dev);
	TEST_ASSERT_EQUAL_STRING("lamp", recorder.entity->id);
	TEST_ASSERT_EQUAL_STRING("debounce_ms", recorder.param->id);
	TEST_ASSERT_EQUAL_UINT32(125u, recorder.value.as.uint_value);
	stored = memory_find(&memory, "lamp.debounce_ms");
	TEST_ASSERT_TRUE(stored != NULL);
	TEST_ASSERT_EQUAL_UINT32(125u, stored->value.as.uint_value);

	value.id = "debounce_ms";
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_set(&dev, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);

	value.id = NULL;
	value.type = HQ_ENTITY_VALUE_BOOL;
	value.as.boolean = true;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_TYPE_MISMATCH,
			      hq_entity_param_set(&dev, "lamp", "debounce_ms", &value));
	value.type = HQ_ENTITY_VALUE_UINT;
	value.as.uint_value = 5001u;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_param_set(&dev, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
	TEST_ASSERT_EQUAL_UINT(1u, recorder.calls);
	TEST_ASSERT_EQUAL_UINT32(125u, stored->value.as.uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_UINT32(125u, value.as.uint_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&reloaded, &parameter_device_desc,
					     reload_storage, TEST_PARAM_STORAGE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_param_changed(&reloaded, "lamp",
							 record_param_change, &recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_load(&reloaded, &store));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&reloaded, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_UINT32(125u, value.as.uint_value);
	TEST_ASSERT_EQUAL_UINT(2u, recorder.calls);
	TEST_ASSERT_EQUAL_PTR(&reloaded, recorder.dev);
	TEST_ASSERT_EQUAL_UINT32(125u, recorder.value.as.uint_value);
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
}

static void test_configure_persists_without_command_handler(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_PARAM_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };
	memory_store_t memory = { 0 };
	hq_entity_param_store_t store = {
		.context = &memory,
		.load = memory_load,
		.save = memory_save,
	};
	command_recorder_t device_recorder = { 0 };
	command_recorder_t lamp_recorder = { 0 };
	param_change_recorder_t change_recorder = { 0 };
	hq_entity_command_result_t result = { 0 };
	memory_entry_t *stored;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_parameter_device(&dev, storage, &store));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, NULL, record_command,
							 &device_recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "lamp", record_command,
							 &lamp_recorder));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_on_param_changed(&dev, "lamp",
							 record_param_change, &change_recorder));

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "debounce_ms", "250",
						  &result));
	TEST_ASSERT_EQUAL_STRING("ok", result.code);
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
	TEST_ASSERT_EQUAL_UINT(1u, change_recorder.calls);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "debounce_ms", &value));
	TEST_ASSERT_EQUAL_UINT32(250u, value.as.uint_value);
	stored = memory_find(&memory, "lamp.debounce_ms");
	TEST_ASSERT_TRUE(stored != NULL);
	TEST_ASSERT_EQUAL_UINT32(250u, stored->value.as.uint_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      dispatch_configure(&dev, "lamp", "debounce_ms", "5001",
						  &result));
	TEST_ASSERT_EQUAL_STRING("invalid_param", result.code);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      dispatch_configure(&dev, "lamp", "debounce_ms", "12x",
						  &result));
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
	TEST_ASSERT_EQUAL_UINT(1u, change_recorder.calls);
	TEST_ASSERT_EQUAL_UINT32(250u, stored->value.as.uint_value);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "debounce_ms", "250",
						  &result));
	TEST_ASSERT_EQUAL_UINT(1u, memory.saves);
	TEST_ASSERT_EQUAL_UINT(1u, change_recorder.calls);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, NULL, "enabled", "false", &result));
	TEST_ASSERT_EQUAL_UINT(2u, memory.saves);
	TEST_ASSERT_TRUE(memory_find(&memory, "enabled") != NULL);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, NULL, "enabled", &value));
	TEST_ASSERT_FALSE(value.as.boolean);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "mode", "hold", &result));
	TEST_ASSERT_EQUAL_UINT(3u, memory.saves);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "mode", &value));
	TEST_ASSERT_EQUAL_STRING("hold", value.as.string);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      dispatch_configure(&dev, "lamp", "mode", "other", &result));
	TEST_ASSERT_EQUAL_UINT(3u, memory.saves);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "mode", &value));
	TEST_ASSERT_EQUAL_STRING("hold", value.as.string);
	TEST_ASSERT_EQUAL_UINT(0u, device_recorder.calls);
	TEST_ASSERT_EQUAL_UINT(0u, lamp_recorder.calls);
}

static void test_configure_scalar_conversions(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_PARAM_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };
	memory_store_t memory = { 0 };
	hq_entity_param_store_t store = {
		.context = &memory,
		.load = memory_load,
		.save = memory_save,
	};
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_parameter_device(&dev, storage, &store));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "invert", "true", &result));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "invert", &value));
	TEST_ASSERT_TRUE(value.as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "offset", "-9", &result));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "offset", &value));
	TEST_ASSERT_EQUAL_INT32(-9, value.as.int_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "ratio", "0.25", &result));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "ratio", &value));
	TEST_ASSERT_EQUAL_FLOAT(0.25f, value.as.float_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(&dev, "lamp", "label", "hello world",
						  &result));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "label", &value));
	TEST_ASSERT_EQUAL_STRING("hello world", value.as.string);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      dispatch_configure(&dev, "lamp", "ratio", "nan", &result));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "ratio", &value));
	TEST_ASSERT_EQUAL_FLOAT(0.25f, value.as.float_value);
}

/* The transport frees its payload as soon as configure returns. */
static void configure_from_temporary_buffer(hq_entity_t *dev, const char *param,
					    const char *text)
{
	hq_entity_command_result_t result = { 0 };
	size_t size = strlen(text) + 1u;
	char *buffer = malloc(size);

	TEST_ASSERT_TRUE(buffer != NULL);
	memcpy(buffer, text, size);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      dispatch_configure(dev, "lamp", param, buffer, &result));
	memset(buffer, 'x', size - 1u);
	free(buffer);
}

static void test_configured_text_outlives_the_caller_buffer(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_PARAM_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &parameter_device_desc, storage,
					     TEST_PARAM_STORAGE_COUNT));
	configure_from_temporary_buffer(&dev, "mode", "hold");
	configure_from_temporary_buffer(&dev, "label", "front door");
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "mode", &value));
	TEST_ASSERT_EQUAL_STRING("hold", value.as.string);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "label", &value));
	TEST_ASSERT_EQUAL_STRING("front door", value.as.string);
}

static const char *const text_modes[] = { "idle", "busy" };

static const hq_entity_field_desc_t text_state[] = {
	{
		.id = "mode",
		.type = HQ_ENTITY_VALUE_ENUM,
		.enum_values = text_modes,
		.enum_value_count = sizeof(text_modes) / sizeof(text_modes[0]),
	},
	{
		.id = "code",
		.type = HQ_ENTITY_VALUE_STRING,
		.max_length = 4u,
	},
	{
		.id = "note",
		.type = HQ_ENTITY_VALUE_STRING,
	},
};

static const hq_entity_desc_t text_entities[] = {
	{
		.id = "text",
		.state = text_state,
		.state_count = sizeof(text_state) / sizeof(text_state[0]),
	},
};

static const hq_entity_device_desc_t text_device_desc = {
	.id = "text_demo",
	.entities = text_entities,
	.entity_count = sizeof(text_entities) / sizeof(text_entities[0]),
};

#define TEST_TEXT_STORAGE_COUNT                                                \
	(sizeof(text_state) / sizeof(text_state[0]) +                            \
	 HQ_ENTITY_STRING_SLOTS(4u + 1u +                                        \
				HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH + 1u))

static void set_from_temporary_buffer(hq_entity_t *dev, const char *field,
				      const char *text)
{
	size_t size = strlen(text) + 1u;
	char *buffer = malloc(size);

	TEST_ASSERT_TRUE(buffer != NULL);
	memcpy(buffer, text, size);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(dev, "text", field, buffer));
	memset(buffer, 'x', size - 1u);
	free(buffer);
}

static void test_state_text_outlives_the_caller_buffer(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_TEXT_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };
	const char *text = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &text_device_desc, storage,
					     TEST_TEXT_STORAGE_COUNT));
	set_from_temporary_buffer(&dev, "mode", "busy");
	set_from_temporary_buffer(&dev, "code", "ab12");
	set_from_temporary_buffer(&dev, "note", "open the door");

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&dev, "text", "mode", &value));
	TEST_ASSERT_TRUE(value.as.string == text_modes[1]);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "text", "code", &text));
	TEST_ASSERT_EQUAL_STRING("ab12", text);
	/* A value may be derived from the one it replaces. */
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&dev, "text", "code", text + 1));
	TEST_ASSERT_EQUAL_STRING("b12", text);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "text", "note", &text));
	TEST_ASSERT_EQUAL_STRING("open the door", text);
}

static void test_state_text_limits(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_TEXT_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };
	const char *text = NULL;
	char longest[HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH + 2u];

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INSUFFICIENT_STORAGE,
			      hq_entity_init(&dev, &text_device_desc, storage,
					     TEST_TEXT_STORAGE_COUNT - 1u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &text_device_desc, storage,
					     TEST_TEXT_STORAGE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_set_string(&dev, "text", "code", "12345"));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_set_string(&dev, "text", "mode", "other"));
	memset(longest, 'a', sizeof(longest) - 1u);
	longest[sizeof(longest) - 1u] = '\0';
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      hq_entity_set_string(&dev, "text", "note", longest));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "text", "code", &text));
	TEST_ASSERT_EQUAL_STRING("", text);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_state(&dev, "text", "mode", &value));
	TEST_ASSERT_EQUAL_STRING("", value.as.string);
	longest[sizeof(longest) - 2u] = '\0';
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_string(&dev, "text", "note", longest));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_get_string(&dev, "text", "note", &text));
	TEST_ASSERT_EQUAL_STRING(longest, text);
}

static void test_configure_rejects_a_string_that_does_not_fit(void)
{
	hq_entity_t dev;
	hq_entity_value_t storage[TEST_PARAM_STORAGE_COUNT];
	hq_entity_value_t value = { 0 };
	hq_entity_command_result_t result = { 0 };
	char text[HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH + 2u];

	memset(text, 'a', sizeof(text) - 1u);
	text[sizeof(text) - 1u] = '\0';
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &parameter_device_desc, storage,
					     TEST_PARAM_STORAGE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_PARAM,
			      dispatch_configure(&dev, "lamp", "label", text, &result));
	TEST_ASSERT_EQUAL_STRING("invalid_param", result.code);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "lamp", "label", &value));
	TEST_ASSERT_EQUAL_STRING("lamp", value.as.string);
}

void setUp(void)
{
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_game_active_and_failsafe);
	RUN_TEST(test_game_command_sets_the_flag_and_keeps_the_latch);
	RUN_TEST(test_game_command_is_offered_to_the_device_handler_first);
	RUN_TEST(test_reset_clears_the_latch_calls_hooks_and_reports_state);
	RUN_TEST(test_latch_rejects_commands_that_drive_an_output);
	RUN_TEST(test_configure_while_latched_reapplies_the_failsafe_hook);
	RUN_TEST(test_defaults_and_caller_storage_layout);
	RUN_TEST(test_typed_setters_and_getters);
	RUN_TEST(test_callback_only_for_real_changes);
	RUN_TEST(test_invalid_ids_types_and_arguments);
	RUN_TEST(test_initialization_validation);
	RUN_TEST(test_event_emit_callback);
	RUN_TEST(test_dispatch_accepts_typed_params);
	RUN_TEST(test_dispatch_unknown_command);
	RUN_TEST(test_dispatch_invalid_params);
	RUN_TEST(test_dispatch_rejected);
	RUN_TEST(test_device_command_handler);
	RUN_TEST(test_param_defaults_set_reload_and_invalid);
	RUN_TEST(test_configure_persists_without_command_handler);
	RUN_TEST(test_configure_scalar_conversions);
	RUN_TEST(test_configured_text_outlives_the_caller_buffer);
	RUN_TEST(test_state_text_outlives_the_caller_buffer);
	RUN_TEST(test_state_text_limits);
	RUN_TEST(test_configure_rejects_a_string_that_does_not_fit);
	return UNITY_END();
}
