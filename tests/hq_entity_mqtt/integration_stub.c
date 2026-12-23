#include "integration_stub.h"

#include <stdio.h>
#include <string.h>

hq_integration_stub_t hq_integration_stub;

static void record_result(hq_integration_command_result_t outcome,
			  const char *response)
{
	size_t index = hq_integration_stub.result_count;

	if (index >= STUB_MAX_PUBLICATIONS) {
		return;
	}
	hq_integration_stub.result_outcomes[index] = outcome;
	(void)snprintf(hq_integration_stub.result_responses[index],
		       sizeof(hq_integration_stub.result_responses[index]), "%s",
		       response != NULL ? response : "");
	hq_integration_stub.result_count++;
}

void integration_stub_reset(void)
{
	memset(&hq_integration_stub, 0, sizeof(hq_integration_stub));
	hq_integration_stub.last_callback_result = HQ_INTEGRATION_COMMAND_UNHANDLED;
}

hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data)
{
	hq_integration_stub.command_handler = handler;
	hq_integration_stub.command_user = handler != NULL ? user_data : NULL;
	if (handler != NULL) {
		hq_integration_stub.command_registrations++;
	}
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	hq_integration_stub.heartbeat_handler = handler;
	hq_integration_stub.heartbeat_user = handler != NULL ? user_data : NULL;
	if (handler != NULL) {
		hq_integration_stub.heartbeat_registrations++;
	}
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_publish_state(const char *state_json)
{
	size_t index = hq_integration_stub.state_count;

	if (hq_integration_stub.state_failures_left > 0) {
		hq_integration_stub.state_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	if (state_json == NULL || index >= STUB_MAX_PUBLICATIONS) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	(void)snprintf(hq_integration_stub.states[index],
		       sizeof(hq_integration_stub.states[index]), "%s", state_json);
	hq_integration_stub.state_count++;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json)
{
	size_t index = hq_integration_stub.event_count;

	if (hq_integration_stub.event_failures_left > 0) {
		hq_integration_stub.event_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	if (entity == NULL || name == NULL || index >= STUB_MAX_PUBLICATIONS) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	(void)snprintf(hq_integration_stub.event_entities[index],
		       sizeof(hq_integration_stub.event_entities[index]), "%s", entity);
	(void)snprintf(hq_integration_stub.event_names[index],
		       sizeof(hq_integration_stub.event_names[index]), "%s", name);
	hq_integration_stub.event_has_data[index] =
		data_json != NULL && data_json[0] != '\0';
	if (hq_integration_stub.event_has_data[index]) {
		(void)snprintf(hq_integration_stub.event_data[index],
			       sizeof(hq_integration_stub.event_data[index]), "%s",
			       data_json);
	}
	hq_integration_stub.event_count++;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_publish_deferred_result(
	void *defer_token, hq_integration_command_result_t result,
	const char *response_json)
{
	size_t index;

	for (index = 0; index < STUB_MAX_TOKENS; index++) {
		if (hq_integration_stub.token_active[index] &&
		    hq_integration_stub.tokens[index] == defer_token) {
			hq_integration_stub.token_active[index] = false;
			record_result(result, response_json);
			return HQ_INTEGRATION_OK;
		}
	}
	return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
}

hq_integration_command_result_t
integration_stub_deliver_command(const char *name, const char *payload_json)
{
	hq_integration_command_t command;
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES] = { 0 };
	hq_integration_command_result_t result;
	size_t index;

	if (hq_integration_stub.command_handler == NULL) {
		return HQ_INTEGRATION_COMMAND_UNHANDLED;
	}
	for (index = 0; index < STUB_MAX_TOKENS; index++) {
		size_t candidate = (hq_integration_stub.next_token + index) %
				   STUB_MAX_TOKENS;

		if (!hq_integration_stub.token_active[candidate]) {
			index = candidate;
			break;
		}
	}
	if (index >= STUB_MAX_TOKENS || hq_integration_stub.token_active[index]) {
		return HQ_INTEGRATION_COMMAND_UNHANDLED;
	}
	hq_integration_stub.tokens[index] = &hq_integration_stub.tokens[index];
	hq_integration_stub.token_active[index] = true;
	hq_integration_stub.next_token = (index + 1u) % STUB_MAX_TOKENS;
	memset(&command, 0, sizeof(command));
	command.name = name;
	command.payload_json = payload_json;
	command.defer_token = hq_integration_stub.tokens[index];
	result = hq_integration_stub.command_handler(
		&command, response, sizeof(response), hq_integration_stub.command_user);
	hq_integration_stub.last_callback_result = result;
	(void)snprintf(hq_integration_stub.callback_response,
		       sizeof(hq_integration_stub.callback_response), "%s", response);
	if (result == HQ_INTEGRATION_COMMAND_DEFERRED) {
		return result;
	}
	hq_integration_stub.token_active[index] = false;
	if (result == HQ_INTEGRATION_COMMAND_ACCEPTED ||
	    result == HQ_INTEGRATION_COMMAND_REJECTED) {
		record_result(result, response);
	}
	return result;
}

void integration_stub_deliver_heartbeat(uint32_t seq)
{
	if (hq_integration_stub.heartbeat_handler != NULL) {
		hq_integration_stub.heartbeat_handler(1000000u, seq,
						      hq_integration_stub.heartbeat_user);
	}
}
