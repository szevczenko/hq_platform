#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "hq_config.h"
#include "hq_entity_mqtt.h"
#include "integration_stub.h"
#include "unity.h"

#define TEST_STORAGE_CAPACITY 16u
#define TEST_HANDLER_PARAMS 8u

static const char *const modes[] = { "auto", "manual" };

static const hq_entity_field_desc_t out_state[] = {
	{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL },
	{ .id = "level", .type = HQ_ENTITY_VALUE_UINT,
	  .default_value = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 2u } },
	{ .id = "offset", .type = HQ_ENTITY_VALUE_INT,
	  .default_value = { .type = HQ_ENTITY_VALUE_INT, .as.int_value = -3 } },
	{ .id = "ratio", .type = HQ_ENTITY_VALUE_FLOAT,
	  .default_value = { .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 0.5f } },
	{ .id = "label", .type = HQ_ENTITY_VALUE_STRING,
	  .default_value = { .type = HQ_ENTITY_VALUE_STRING, .as.string = "lamp" } },
	{ .id = "mode", .type = HQ_ENTITY_VALUE_ENUM,
	  .default_value = { .type = HQ_ENTITY_VALUE_ENUM, .as.string = "auto" },
	  .enum_values = modes, .enum_value_count = 2u },
};

static const hq_entity_field_desc_t meter_state[] = {
	{ .id = "count", .type = HQ_ENTITY_VALUE_UINT },
};

static const char *const out_events[] = { "changed" };

static const hq_entity_field_desc_t out_set_params[] = {
	{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .required = true },
	{ .id = "level", .type = HQ_ENTITY_VALUE_UINT },
	{ .id = "offset", .type = HQ_ENTITY_VALUE_INT },
	{ .id = "ratio", .type = HQ_ENTITY_VALUE_FLOAT },
	{ .id = "label", .type = HQ_ENTITY_VALUE_STRING },
	{ .id = "mode", .type = HQ_ENTITY_VALUE_ENUM,
	  .enum_values = modes, .enum_value_count = 2u },
};

static const hq_entity_command_desc_t out_commands[] = {
	{ .id = "set", .wire_name = "out.set", .params = out_set_params,
	  .param_count = sizeof(out_set_params) / sizeof(out_set_params[0]) },
	{ .id = "reject", .wire_name = "out.reject" },
};

static const hq_entity_field_desc_t out_parameters[] = {
	{ .id = "threshold", .type = HQ_ENTITY_VALUE_UINT,
	  .default_value = { .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 7u } },
	{ .id = "name", .type = HQ_ENTITY_VALUE_STRING,
	  .default_value = { .type = HQ_ENTITY_VALUE_STRING, .as.string = "primary" } },
};

static const hq_entity_field_desc_t device_parameters[] = {
	{ .id = "enabled", .type = HQ_ENTITY_VALUE_BOOL,
	  .default_value = { .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true } },
};

static const hq_entity_desc_t entities[] = {
	{ .id = "out", .name = "Output", .type = "output",
	  .state = out_state, .state_count = sizeof(out_state) / sizeof(out_state[0]),
	  .events = out_events, .event_count = 1u,
	  .commands = out_commands,
	  .command_count = sizeof(out_commands) / sizeof(out_commands[0]),
	  .parameters = out_parameters,
	  .parameter_count = sizeof(out_parameters) / sizeof(out_parameters[0]) },
	{ .id = "meter", .name = "Meter", .type = "sensor",
	  .state = meter_state,
	  .state_count = sizeof(meter_state) / sizeof(meter_state[0]) },
};

static const hq_entity_device_desc_t device_desc = {
	.id = "demo", .name = "Demo", .entities = entities,
	.entity_count = sizeof(entities) / sizeof(entities[0]),
	.parameters = device_parameters,
	.parameter_count = sizeof(device_parameters) / sizeof(device_parameters[0]),
};

static hq_entity_t dev;
static hq_entity_value_t storage[TEST_STORAGE_CAPACITY];
static unsigned int handler_calls;
static hq_entity_value_t handler_params[TEST_HANDLER_PARAMS];
static size_t handler_param_count;
static char handler_strings[TEST_HANDLER_PARAMS][32];

static hq_entity_status_t out_handler(hq_entity_t *device,
				      const hq_entity_desc_t *entity,
				      const hq_entity_command_desc_t *command,
				      const hq_entity_value_t *params, size_t count,
				      hq_entity_command_result_t *result, void *user)
{
	size_t index;

	(void)entity;
	(void)user;
	handler_calls++;
	handler_param_count = count;
	memset(handler_params, 0, sizeof(handler_params));
	for (index = 0; index < count && index < TEST_HANDLER_PARAMS; index++) {
		handler_params[index] = params[index];
		if (params[index].type == HQ_ENTITY_VALUE_STRING ||
		    params[index].type == HQ_ENTITY_VALUE_ENUM) {
			(void)snprintf(handler_strings[index],
				       sizeof(handler_strings[index]), "%s",
				       params[index].as.string);
			handler_params[index].as.string = handler_strings[index];
		}
	}
	if (strcmp(command->wire_name, "out.reject") == 0) {
		result->error = "no";
		return HQ_ENTITY_ERR_REJECTED;
	}
	for (index = 0; index < count; index++) {
		if (strcmp(params[index].id, "on") == 0) {
			(void)hq_entity_set_bool(device, "out", "on",
						 params[index].as.boolean);
		} else if (strcmp(params[index].id, "level") == 0) {
			(void)hq_entity_set_uint(device, "out", "level",
						 params[index].as.uint_value);
		} else if (strcmp(params[index].id, "offset") == 0) {
			(void)hq_entity_set_int(device, "out", "offset",
						params[index].as.int_value);
		} else if (strcmp(params[index].id, "label") == 0) {
			(void)hq_entity_set_string(device, "out", "label",
						   handler_strings[index]);
		}
	}
	return HQ_ENTITY_OK;
}

static cJSON *parse_document(const char *text)
{
	cJSON *document = cJSON_ParseWithOpts(text, NULL, true);

	TEST_ASSERT_NOT_NULL(document);
	return document;
}

static cJSON *object_member(cJSON *object, const char *name)
{
	cJSON *member = cJSON_GetObjectItemCaseSensitive(object, name);

	TEST_ASSERT_NOT_NULL(member);
	return member;
}

static void drain_initial_state(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 0u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);
	hq_integration_stub.state_count = 0u;
	hq_integration_stub.event_count = 0u;
	hq_integration_stub.result_count = 0u;
}

void setUp(void)
{
	integration_stub_reset();
	memset(&dev, 0, sizeof(dev));
	memset(storage, 0, sizeof(storage));
	handler_calls = 0u;
	handler_param_count = 0u;
	memset(handler_params, 0, sizeof(handler_params));
	memset(handler_strings, 0, sizeof(handler_strings));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_init(&dev, &device_desc, storage,
					     TEST_STORAGE_CAPACITY));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_register_handler(&dev, "out", out_handler, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_start(&dev));
}

void tearDown(void)
{
	hq_entity_mqtt_stop(&dev);
}

static void test_start_and_state_publication_on_change(void)
{
	cJSON *root;
	cJSON *out;
	cJSON *params;

	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.command_registrations);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.heartbeat_registrations);
	TEST_ASSERT_NOT_NULL(hq_integration_stub.command_handler);
	TEST_ASSERT_NOT_NULL(hq_integration_stub.heartbeat_handlers[0]);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_ALREADY_INITIALIZED,
			      hq_entity_mqtt_start(&dev));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 10u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);
	root = parse_document(hq_integration_stub.states[0]);
	out = object_member(root, "out");
	TEST_ASSERT_TRUE(cJSON_IsFalse(object_member(out, "on")));
	TEST_ASSERT_EQUAL_UINT32(2u, object_member(out, "level")->valueint);
	TEST_ASSERT_EQUAL_INT32(-3, object_member(out, "offset")->valueint);
	TEST_ASSERT_EQUAL_FLOAT(0.5f, object_member(out, "ratio")->valuedouble);
	TEST_ASSERT_EQUAL_STRING("lamp", object_member(out, "label")->valuestring);
	TEST_ASSERT_EQUAL_STRING("auto", object_member(out, "mode")->valuestring);
	TEST_ASSERT_TRUE(cJSON_IsFalse(object_member(root, "failsafe")));
	params = object_member(root, "params");
	TEST_ASSERT_TRUE(cJSON_IsTrue(object_member(params, "enabled")));
	TEST_ASSERT_EQUAL_UINT32(7u, object_member(params, "out.threshold")->valueint);
	TEST_ASSERT_EQUAL_STRING("primary",
				 object_member(params, "out.name")->valuestring);
	cJSON_Delete(root);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 11u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_uint(&dev, "meter", "count", 4u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 12u));
	TEST_ASSERT_EQUAL_UINT(2u, hq_integration_stub.state_count);
	root = parse_document(hq_integration_stub.states[1]);
	TEST_ASSERT_EQUAL_UINT32(
		4u, object_member(object_member(root, "meter"), "count")->valueint);
	cJSON_Delete(root);
}

static void test_parameter_change_also_publishes_state(void)
{
	hq_entity_value_t value = { .type = HQ_ENTITY_VALUE_UINT,
				    .as.uint_value = 9u };
	cJSON *root;

	drain_initial_state();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_set(&dev, "out", "threshold", &value));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);
	root = parse_document(hq_integration_stub.states[0]);
	TEST_ASSERT_EQUAL_UINT32(
		9u, object_member(object_member(root, "params"), "out.threshold")->valueint);
	cJSON_Delete(root);
}

static bool add_member(struct cJSON *state, void *user)
{
	return cJSON_AddNumberToObject(state, "extra",
				       *(const unsigned int *)user) != NULL;
}

static void test_application_state_members_are_published_on_change(void)
{
	unsigned int extra = 1u;
	cJSON *root;

	drain_initial_state();
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_entity_mqtt_set_state_members(&dev, add_member,
							       &extra));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 2u));
	extra = 2u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 3u));
	TEST_ASSERT_EQUAL_UINT(2u, hq_integration_stub.state_count);
	root = parse_document(hq_integration_stub.states[1]);
	TEST_ASSERT_EQUAL_INT(2, object_member(root, "extra")->valueint);
	cJSON_Delete(root);
}

static void test_command_waits_for_step_and_converts_all_param_types(void)
{
	cJSON *response;

	drain_initial_state();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command(
			"out.set",
			"{\"on\":true,\"level\":42,\"offset\":-9,"
			"\"ratio\":0.25,\"label\":\"hello\",\"mode\":\"manual\"}"));
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.state_count);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 100u));
	TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(6u, handler_param_count);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_BOOL, handler_params[0].type);
	TEST_ASSERT_TRUE(handler_params[0].as.boolean);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_UINT, handler_params[1].type);
	TEST_ASSERT_EQUAL_UINT32(42u, handler_params[1].as.uint_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_INT, handler_params[2].type);
	TEST_ASSERT_EQUAL_INT32(-9, handler_params[2].as.int_value);
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_VALUE_FLOAT, handler_params[3].type);
	TEST_ASSERT_EQUAL_FLOAT(0.25f, handler_params[3].as.float_value);
	TEST_ASSERT_EQUAL_STRING("hello", handler_params[4].as.string);
	TEST_ASSERT_EQUAL_STRING("manual", handler_params[5].as.string);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	response = parse_document(hq_integration_stub.result_responses[0]);
	TEST_ASSERT_EQUAL_STRING("ok", object_member(response, "code")->valuestring);
	cJSON_Delete(response);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 101u));
	TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.state_count);
}

static void assert_rejected_command(const char *name, const char *payload,
				    const char *code)
{
	cJSON *response;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_DEFERRED,
			      integration_stub_deliver_command(name, payload));
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 50u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_REJECTED,
			      hq_integration_stub.result_outcomes[0]);
	response = parse_document(hq_integration_stub.result_responses[0]);
	TEST_ASSERT_EQUAL_STRING(code, object_member(response, "code")->valuestring);
	cJSON_Delete(response);
	hq_integration_stub.result_count = 0u;
}

static void test_command_errors_are_results_from_step(void)
{
	drain_initial_state();
	assert_rejected_command("out.missing", "{", "unknown_command");
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	assert_rejected_command("out.set", "{\"on\":1}", "invalid_param");
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	assert_rejected_command("out.set",
				"{\"on\":true,\"ratio\":1e100}", "invalid_param");
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	assert_rejected_command("out.set", "{", "invalid_param");
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	assert_rejected_command("out.reject", "{}", "rejected");
	TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
}

static void test_configure_command_uses_entity_runtime(void)
{
	hq_entity_value_t value;

	drain_initial_state();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command(
			"configure",
			"{\"entity\":\"out\",\"id\":\"threshold\",\"value\":\"19\"}"));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_param_get(&dev, "out", "threshold", &value));
	TEST_ASSERT_EQUAL_UINT32(19u, value.as.uint_value);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
}

static void test_events_are_serialized_and_forwarded_from_step(void)
{
	hq_entity_value_t data[] = {
		{ .id = "on", .type = HQ_ENTITY_VALUE_BOOL, .as.boolean = true },
		{ .id = "level", .type = HQ_ENTITY_VALUE_UINT, .as.uint_value = 3u },
		{ .id = "offset", .type = HQ_ENTITY_VALUE_INT, .as.int_value = -2 },
		{ .id = "ratio", .type = HQ_ENTITY_VALUE_FLOAT, .as.float_value = 0.75f },
		{ .id = "label", .type = HQ_ENTITY_VALUE_STRING, .as.string = "tag" },
		{ .id = "mode", .type = HQ_ENTITY_VALUE_ENUM, .as.string = "manual" },
	};
	cJSON *event;

	drain_initial_state();
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "out", "changed", data,
					     sizeof(data) / sizeof(data[0])));
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.event_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.event_count);
	TEST_ASSERT_EQUAL_STRING("out", hq_integration_stub.event_entities[0]);
	TEST_ASSERT_EQUAL_STRING("changed", hq_integration_stub.event_names[0]);
	TEST_ASSERT_TRUE(hq_integration_stub.event_has_data[0]);
	event = parse_document(hq_integration_stub.event_data[0]);
	TEST_ASSERT_TRUE(cJSON_IsTrue(object_member(event, "on")));
	TEST_ASSERT_EQUAL_UINT32(3u, object_member(event, "level")->valueint);
	TEST_ASSERT_EQUAL_INT32(-2, object_member(event, "offset")->valueint);
	TEST_ASSERT_EQUAL_FLOAT(0.75f, object_member(event, "ratio")->valuedouble);
	TEST_ASSERT_EQUAL_STRING("tag", object_member(event, "label")->valuestring);
	TEST_ASSERT_EQUAL_STRING("manual", object_member(event, "mode")->valuestring);
	cJSON_Delete(event);

	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "out", "changed", NULL, 0u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 2u));
	TEST_ASSERT_EQUAL_UINT(2u, hq_integration_stub.event_count);
	TEST_ASSERT_FALSE(hq_integration_stub.event_has_data[1]);
}

static void test_failed_event_publication_is_retried(void)
{
	drain_initial_state();
	hq_integration_stub.event_failures_left = 1;
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_emit(&dev, "out", "changed", NULL, 0u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.event_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 2u));
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.event_count);
}

static unsigned int observed_heartbeats;

static void count_heartbeat(uint32_t seq, void *user)
{
	(void)seq;
	(void)user;
	observed_heartbeats++;
}

static void test_heartbeat_only_reaches_the_observer(void)
{
	drain_initial_state();
	observed_heartbeats = 0u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_entity_mqtt_set_heartbeat_observer(
				      &dev, count_heartbeat, NULL));
	integration_stub_deliver_heartbeat(7u);
	TEST_ASSERT_EQUAL_UINT(0u, observed_heartbeats);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 100u));
	TEST_ASSERT_EQUAL_UINT(1u, observed_heartbeats);
	TEST_ASSERT_FALSE(hq_entity_is_game_active(&dev));

	/* The adapter has no timeout of its own. */
	TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
			      hq_entity_set_game_active(&dev, true));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_entity_mqtt_step(&dev, 3600000u));
	TEST_ASSERT_TRUE(hq_entity_is_game_active(&dev));
	TEST_ASSERT_FALSE(hq_entity_is_failsafe(&dev));
}

static void assert_refused(const char *name, const char *payload,
			   const char *code)
{
	cJSON *response;

	hq_integration_stub.result_count = 0u;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_REJECTED,
			      integration_stub_deliver_command(name, payload));
	response = parse_document(hq_integration_stub.callback_response);
	TEST_ASSERT_EQUAL_STRING(code, object_member(response, "code")->valuestring);
	cJSON_Delete(response);
}

static void test_oversized_command_is_answered_malformed(void)
{
	static char payload[HQ_ENTITY_MQTT_COMMAND_PAYLOAD_MAX_BYTES + 1u];
	char name[HQ_INTEGRATION_COMMAND_NAME_MAX_LEN + 2u];

	drain_initial_state();
	memset(name, 'n', sizeof(name) - 1u);
	name[sizeof(name) - 1u] = '\0';
	assert_refused(name, "{}", "malformed");

	memset(payload, ' ', sizeof(payload) - 1u);
	payload[0] = '{';
	payload[sizeof(payload) - 2u] = '}';
	payload[sizeof(payload) - 1u] = '\0';
	assert_refused("out.set", payload, "malformed");
}

static void test_every_overflow_is_reported_in_the_same_step(void)
{
	size_t index;

	drain_initial_state();
	for (index = 0; index <= HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE; index++) {
		(void)integration_stub_deliver_command("out.set", "{\"on\":true}");
	}
	for (index = 0; index <= HQ_ENTITY_MQTT_EVENT_QUEUE_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(HQ_ENTITY_OK,
				      hq_entity_emit(&dev, "out", "changed", NULL,
						     0u));
	}
	for (index = 0; index <= HQ_ENTITY_MQTT_HEARTBEAT_QUEUE_SIZE; index++) {
		integration_stub_deliver_heartbeat((uint32_t)index);
	}
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 2u));
}

static void test_unpublished_result_is_published_by_a_later_step(void)
{
	cJSON *response;

	drain_initial_state();
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out.set", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out.reject", "{}"));
	hq_integration_stub.result_failures_left = 2;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_UINT(2u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_entity_mqtt_step(&dev, 2u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_step(&dev, 3u));
	TEST_ASSERT_EQUAL_UINT(2u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(2u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_ACCEPTED,
			      hq_integration_stub.result_outcomes[0]);
	response = parse_document(hq_integration_stub.result_responses[0]);
	TEST_ASSERT_EQUAL_STRING("ok", object_member(response, "code")->valuestring);
	cJSON_Delete(response);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_COMMAND_REJECTED,
			      hq_integration_stub.result_outcomes[1]);
}

static void test_command_ring_accepts_its_bound_and_rejects_overflow(void)
{
	size_t index;

	drain_initial_state();
	for (index = 0; index < HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(
			HQ_INTEGRATION_COMMAND_DEFERRED,
			integration_stub_deliver_command("out.set", "{\"on\":true}"));
	}
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_REJECTED,
		integration_stub_deliver_command("out.set", "{\"on\":true}"));
	TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.result_count);
	TEST_ASSERT_NOT_NULL(strstr(hq_integration_stub.result_responses[0],
				    "\"code\":\"busy\""));

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_UINT(HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE, handler_calls);
	TEST_ASSERT_EQUAL_UINT(HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE + 1u,
			       hq_integration_stub.result_count);
}

static void test_unsent_results_keep_their_place_in_the_queue(void)
{
	size_t index;

	drain_initial_state();
	for (index = 0; index < HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE; index++) {
		TEST_ASSERT_EQUAL_INT(
			HQ_INTEGRATION_COMMAND_DEFERRED,
			integration_stub_deliver_command("out.set", "{\"on\":true}"));
	}
	hq_integration_stub.result_failures_left = 1;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_TRANSPORT,
			      hq_entity_mqtt_step(&dev, 1u));
	TEST_ASSERT_EQUAL_UINT(HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE, handler_calls);
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_REJECTED,
		integration_stub_deliver_command("out.set", "{\"on\":true}"));
	hq_integration_stub.result_count = 0u;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_NO_RESOURCE,
			      hq_entity_mqtt_step(&dev, 2u));
	TEST_ASSERT_EQUAL_UINT(HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE,
			       hq_integration_stub.result_count);
	TEST_ASSERT_EQUAL_INT(
		HQ_INTEGRATION_COMMAND_DEFERRED,
		integration_stub_deliver_command("out.set", "{\"on\":true}"));
}

static void test_stop_unregisters_callbacks(void)
{
	hq_entity_mqtt_stop(&dev);
	TEST_ASSERT_NULL(hq_integration_stub.command_handler);
	TEST_ASSERT_NULL(hq_integration_stub.heartbeat_handlers[0]);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_entity_mqtt_step(&dev, 0u));
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_entity_mqtt_start(&dev));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_start_and_state_publication_on_change);
	RUN_TEST(test_parameter_change_also_publishes_state);
	RUN_TEST(test_application_state_members_are_published_on_change);
	RUN_TEST(test_command_waits_for_step_and_converts_all_param_types);
	RUN_TEST(test_command_errors_are_results_from_step);
	RUN_TEST(test_configure_command_uses_entity_runtime);
	RUN_TEST(test_events_are_serialized_and_forwarded_from_step);
	RUN_TEST(test_failed_event_publication_is_retried);
	RUN_TEST(test_heartbeat_only_reaches_the_observer);
	RUN_TEST(test_oversized_command_is_answered_malformed);
	RUN_TEST(test_every_overflow_is_reported_in_the_same_step);
	RUN_TEST(test_unpublished_result_is_published_by_a_later_step);
	RUN_TEST(test_command_ring_accepts_its_bound_and_rejects_overflow);
	RUN_TEST(test_unsent_results_keep_their_place_in_the_queue);
	RUN_TEST(test_stop_unregisters_callbacks);
	return UNITY_END();
}
