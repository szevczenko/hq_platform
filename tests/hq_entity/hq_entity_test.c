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

static const hq_entity_desc_t entities[] = {
	{
		.id = "lamp",
		.name = "Lamp",
		.type = "output",
		.state = lamp_state,
		.state_count = sizeof(lamp_state) / sizeof(lamp_state[0]),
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
	return UNITY_END();
}
