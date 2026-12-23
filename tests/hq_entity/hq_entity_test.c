#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hq_entity.h"
#include "unity.h"

enum {
	TEST_STATE_COUNT = 6,
	TEST_STORAGE_CAPACITY = TEST_STATE_COUNT + 1,
};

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
		.params = lamp_set_params,
		.param_count = sizeof(lamp_set_params) / sizeof(lamp_set_params[0]),
	},
	{
		.id = "pulse",
		.wire_name = "lamp.pulse",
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

static hq_entity_status_t init_device(hq_entity_t *dev,
				      hq_entity_value_t *storage,
				      size_t capacity)
{
	return hq_entity_init(dev, &device_desc, storage, capacity);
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
	storage[TEST_STATE_COUNT] = sentinel;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STORAGE_CAPACITY));
	TEST_ASSERT_EQUAL_UINT(TEST_STATE_COUNT, dev.state_count);
	TEST_ASSERT_EQUAL_STRING("on", storage[0].id);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_BOOL, storage[0].type);
	TEST_ASSERT_EQUAL_STRING("count", storage[4].id);
	TEST_ASSERT_EQUAL_STRING("sentinel", storage[TEST_STATE_COUNT].id);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_UINT, storage[TEST_STATE_COUNT].type);
	TEST_ASSERT_EQUAL_UINT32(0xA5A5A5A5u, storage[TEST_STATE_COUNT].as.uint_value);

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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	bool bool_value = false;
	uint32_t uint_value = 0u;
	int32_t int_value = 0;
	const char *string_value = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	change_recorder_t recorder = { 0 };
	char same_red[] = "red";

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	change_recorder_t recorder = { 0 };
	uint32_t uint_value = 1234u;
	bool bool_value = true;
	const char *string_value = "unchanged";

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	bool value;
	static const hq_entity_device_desc_t empty_desc = {
		.id = "empty",
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_init(NULL, &device_desc, storage,
					     TEST_STATE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_init(&dev, NULL, storage, TEST_STATE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INVALID_ARGUMENT,
			      hq_entity_init(&dev, &device_desc, NULL, TEST_STATE_COUNT));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_ERR_INSUFFICIENT_STORAGE,
			      init_device(&dev, storage, TEST_STATE_COUNT - 1u));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	event_recorder_t recorder = { 0 };
	hq_entity_value_t data[] = {
		{ .id = "level", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 42u },
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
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
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	command_recorder_t recorder = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };
	hq_entity_value_t params[] = {
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
	};

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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
	hq_entity_value_t storage[TEST_STATE_COUNT];
	command_recorder_t recorder = { 0 };
	hq_entity_command_result_t result = { 0 };

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      init_device(&dev, storage, TEST_STATE_COUNT));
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

void setUp(void)
{
}

void tearDown(void)
{
}

int main(void)
{
	UNITY_BEGIN();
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
	return UNITY_END();
}
