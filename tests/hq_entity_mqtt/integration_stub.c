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

static bool copy_text(char *output, size_t capacity, const char *input)
{
	size_t length;

	if (input == NULL) {
		input = "";
	}
	length = strlen(input);
	if (length >= capacity) {
		return false;
	}
	memcpy(output, input, length + 1u);
	return true;
}

hq_integration_stub_child_t *integration_stub_find_child(const char *device_id)
{
	size_t index;

	if (device_id == NULL) {
		return NULL;
	}
	for (index = 0u; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		hq_integration_stub_child_t *child = &hq_integration_stub.children[index];

		if (child->used && strcmp(child->id, device_id) == 0) {
			return child;
		}
	}
	return NULL;
}

hq_integration_result_t hq_integration_add_child(const hq_integration_child_t *child)
{
	hq_integration_stub_child_t *slot = NULL;
	size_t index;

	if (hq_integration_stub.child_add_failures_left > 0) {
		hq_integration_stub.child_add_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	if (child == NULL || child->id == NULL || child->id[0] == '\0' ||
	    child->name == NULL || child->name[0] == '\0' ||
	    (child->entity_count > 0u && child->entities == NULL) ||
	    integration_stub_find_child(child->id) != NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	for (index = 0u; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		if (!hq_integration_stub.children[index].used) {
			slot = &hq_integration_stub.children[index];
			break;
		}
	}
	if (slot == NULL) {
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}
	memset(slot, 0, sizeof(*slot));
	if (!copy_text(slot->id, sizeof(slot->id), child->id) ||
	    !copy_text(slot->name, sizeof(slot->name), child->name) ||
	    !copy_text(slot->device_type, sizeof(slot->device_type), child->device_type) ||
	    !copy_text(slot->contract_rev, sizeof(slot->contract_rev),
		       child->contract_rev) ||
	    !copy_text(slot->fw_version, sizeof(slot->fw_version), child->fw_version) ||
	    !copy_text(slot->meta_entities_json, sizeof(slot->meta_entities_json),
		       child->meta_entities_json)) {
		memset(slot, 0, sizeof(*slot));
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	slot->entity_count = child->entity_count;
	slot->unsupported = child->unsupported;
	slot->revision_mismatch = child->revision_mismatch;
	slot->used = true;
	hq_integration_stub.child_count++;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	hq_integration_stub_child_t *child = integration_stub_find_child(device_id);

	if (child == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	memset(child, 0, sizeof(*child));
	hq_integration_stub.child_count--;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_set_child_online(const char *device_id,
							 bool online)
{
	hq_integration_stub_child_t *child = integration_stub_find_child(device_id);

	if (child == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	if (hq_integration_stub.child_online_failures_left > 0) {
		hq_integration_stub.child_online_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	child->online = online;
	child->online_updates++;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id, const char *state_json)
{
	hq_integration_stub_child_t *child = integration_stub_find_child(device_id);
	size_t index = hq_integration_stub.child_state_count;

	if (child == NULL || state_json == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	if (hq_integration_stub.child_state_failures_left > 0) {
		hq_integration_stub.child_state_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	if (index >= STUB_MAX_PUBLICATIONS ||
	    !copy_text(hq_integration_stub.child_state_ids[index],
		       sizeof(hq_integration_stub.child_state_ids[index]), device_id) ||
	    !copy_text(hq_integration_stub.child_states[index],
		       sizeof(hq_integration_stub.child_states[index]), state_json)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	hq_integration_stub.child_state_count++;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json)
{
	hq_integration_stub_child_t *child = integration_stub_find_child(device_id);
	size_t index = hq_integration_stub.child_event_count;

	if (child == NULL || entity == NULL || name == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	if (hq_integration_stub.child_event_failures_left > 0) {
		hq_integration_stub.child_event_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	if (index >= STUB_MAX_PUBLICATIONS ||
	    !copy_text(hq_integration_stub.child_event_ids[index],
		       sizeof(hq_integration_stub.child_event_ids[index]), device_id) ||
	    !copy_text(hq_integration_stub.child_event_entities[index],
		       sizeof(hq_integration_stub.child_event_entities[index]), entity) ||
	    !copy_text(hq_integration_stub.child_event_names[index],
		       sizeof(hq_integration_stub.child_event_names[index]), name)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	hq_integration_stub.child_event_has_data[index] =
		data_json != NULL && data_json[0] != '\0';
	if (hq_integration_stub.child_event_has_data[index] &&
	    !copy_text(hq_integration_stub.child_event_data[index],
		       sizeof(hq_integration_stub.child_event_data[index]), data_json)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	child->event_seq++;
	hq_integration_stub.child_event_seq[index] = child->event_seq;
	hq_integration_stub.child_event_count++;
	return HQ_INTEGRATION_OK;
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
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	hq_integration_stub.child_command_handler = handler;
	hq_integration_stub.child_command_user = handler != NULL ? user_data : NULL;
	if (handler != NULL) {
		hq_integration_stub.child_command_registrations++;
	}
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	size_t slot = HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX;

	if (handler == NULL) {
		memset(hq_integration_stub.heartbeat_handlers, 0,
		       sizeof(hq_integration_stub.heartbeat_handlers));
		memset(hq_integration_stub.heartbeat_users, 0,
		       sizeof(hq_integration_stub.heartbeat_users));
		return HQ_INTEGRATION_OK;
	}
	for (size_t index = 0u;
	     index < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX; index++) {
		if (hq_integration_stub.heartbeat_handlers[index] == handler &&
		    hq_integration_stub.heartbeat_users[index] == user_data) {
			return HQ_INTEGRATION_OK;
		}
		if (slot == HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX &&
		    hq_integration_stub.heartbeat_handlers[index] == NULL) {
			slot = index;
		}
	}
	if (slot == HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX) {
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}
	hq_integration_stub.heartbeat_handlers[slot] = handler;
	hq_integration_stub.heartbeat_users[slot] = user_data;
	hq_integration_stub.heartbeat_registrations++;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_off_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
					void *user_data)
{
	if (handler == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	for (size_t index = 0u;
	     index < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX; index++) {
		if (hq_integration_stub.heartbeat_handlers[index] == handler &&
		    hq_integration_stub.heartbeat_users[index] == user_data) {
			hq_integration_stub.heartbeat_handlers[index] = NULL;
			hq_integration_stub.heartbeat_users[index] = NULL;
			break;
		}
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

	if (hq_integration_stub.result_failures_left > 0) {
		hq_integration_stub.result_failures_left--;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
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

hq_integration_command_result_t
integration_stub_deliver_child_command(const char *device_id, const char *name,
				       const char *payload_json)
{
	hq_integration_command_t command;
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES] = { 0 };
	hq_integration_command_result_t result;
	size_t index;

	if (hq_integration_stub.child_command_handler == NULL) {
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
	result = hq_integration_stub.child_command_handler(
		device_id, &command, response, sizeof(response),
		hq_integration_stub.child_command_user);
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
	for (size_t index = 0u;
	     index < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX; index++) {
		hq_integration_heartbeat_fn_t handler =
			hq_integration_stub.heartbeat_handlers[index];

		if (handler != NULL) {
			handler(1000000u, seq, hq_integration_stub.heartbeat_users[index]);
		}
	}
}
