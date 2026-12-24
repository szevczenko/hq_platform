/**
 *******************************************************************************
 * @file    tb_integration.c
 * @brief   ThingsBoard implementation of the hq_integration.h contract
 *
 * The adapter owns the single ThingsBoard client of the image and exposes it
 * through the integration-neutral API:
 *
 *   - init/deinit                     -> tb_client_init()/connect/deinit,
 *   - publish_state                   -> device telemetry document,
 *   - on_command                      -> server-side RPC subscription,
 *   - status                          -> connection/readiness snapshot.
 *
 * Nothing outside the ThingsBoard component includes a tb_* header: this file
 * is the only place where the integration-neutral contract meets the
 * ThingsBoard client.
 *******************************************************************************
 */

#include "hq_integration.h"

#include <stdio.h>
#include <string.h>

#include "osal_log.h"
#include "tb_client.h"
#include "tb_rpc.h"
#include "tb_telemetry.h"

typedef struct tb_integration_state {
	bool initialized;
	tb_client_t *client;
	hq_integration_command_fn_t command_handler;
	void *command_user_data;
	bool command_subscribed;
	int32_t last_error;
	uint32_t published_states;
	uint32_t received_commands;
	char endpoint[HQ_INTEGRATION_ENDPOINT_MAX_LEN + 1u];
	char integration_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char credential[HQ_INTEGRATION_CREDENTIAL_MAX_LEN + 1u];
	char device_name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
} tb_integration_state_t;

static tb_integration_state_t s_integration;

/* RPC trampoline installed by update_command_subscription(). */
static void tb_integration_rpc_callback(const char *method,
					const char *params_json,
					uint32_t request_id, void *user_data);

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool copy_string(char *destination, size_t capacity, const char *source)
{
	size_t length;

	if (source == NULL) {
		destination[0] = '\0';
		return true;
	}

	length = strlen(source);
	if (length >= capacity) {
		return false;
	}
	memcpy(destination, source, length + 1u);
	return true;
}

static void reset_state(void)
{
	memset(&s_integration, 0, sizeof(s_integration));
}

/**
 * Copy an already bounded string into a client configuration field. The
 * caller guarantees that @p source fits (see the length checks in
 * hq_integration_init()), so no truncation can happen and no compiler
 * truncation diagnostic is produced.
 */
static void copy_field(char *destination, size_t capacity, const char *source)
{
	size_t length = strlen(source);

	if (length >= capacity) {
		length = capacity - 1u;
	}
	memcpy(destination, source, length);
	destination[length] = '\0';
}

/**
 * Subscribe to the server-side RPC topic when a handler is registered and the
 * transport is usable. Called from init(), on_command(), on every successful
 * (re)connect and from publish_state(), so a handler registered before the
 * transport came up is picked up as soon as it does.
 */
static void update_command_subscription(void)
{
	if (!s_integration.initialized || s_integration.client == NULL) {
		return;
	}

	if (s_integration.command_handler == NULL) {
		if (s_integration.command_subscribed) {
			(void)tb_rpc_unsubscribe_server(s_integration.client);
			s_integration.command_subscribed = false;
		}
		return;
	}

	if (s_integration.command_subscribed ||
	    !tb_client_is_connected(s_integration.client)) {
		return;
	}

	if (tb_rpc_subscribe_server(s_integration.client,
				    tb_integration_rpc_callback, NULL) == 0) {
		s_integration.command_subscribed = true;
	} else {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		osal_log_warning(
			"[tb-integration] command subscription failed");
	}
}

static void tb_integration_rpc_callback(const char *method,
					const char *params_json,
					uint32_t request_id, void *user_data)
{
	hq_integration_command_t command;
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	hq_integration_command_result_t result;
	const char *payload;

	(void)user_data;

	if (s_integration.command_handler == NULL) {
		return;
	}

	memset(response, 0, sizeof(response));
	command.name = method != NULL ? method : "";
	command.payload_json = params_json != NULL ? params_json : "{}";
	command.request_id = request_id;
	command.defer_token = NULL;

	s_integration.received_commands++;
	result = s_integration.command_handler(&command, response,
					       sizeof(response),
					       s_integration.command_user_data);

	if (result == HQ_INTEGRATION_COMMAND_UNHANDLED ||
	    result == HQ_INTEGRATION_COMMAND_DEFERRED) {
		return;
	}

	if (response[0] != '\0') {
		payload = response;
	} else if (result == HQ_INTEGRATION_COMMAND_ACCEPTED) {
		payload = "{\"ok\":true}";
	} else {
		payload = "{\"ok\":false}";
	}

	if (s_integration.client != NULL) {
		(void)tb_rpc_respond(s_integration.client, request_id, payload);
	}
}

static void tb_integration_on_connect(tb_client_t *client, void *user_data)
{
	(void)client;
	(void)user_data;

	s_integration.last_error = 0;
	update_command_subscription();
}

static void tb_integration_on_disconnect(tb_client_t *client,
					 tb_client_disconnect_reason_t reason,
					 void *user_data)
{
	(void)client;
	(void)reason;
	(void)user_data;

	s_integration.command_subscribed = false;
}

static void
tb_integration_on_connect_failure(tb_client_t *client,
				  tb_client_connect_failure_reason_t reason,
				  void *user_data)
{
	(void)client;
	(void)reason;
	(void)user_data;

	s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
}

/* ------------------------------------------------------------------------- */
/* hq_integration.h implementation                                           */
/* ------------------------------------------------------------------------- */

hq_integration_result_t
hq_integration_init(const hq_integration_config_t *config)
{
	tb_client_config_t client_config;

	if (config == NULL || config->endpoint == NULL ||
	    config->endpoint[0] == '\0' || config->integration_id == NULL ||
	    config->integration_id[0] == '\0') {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (s_integration.initialized) {
		return HQ_INTEGRATION_ERR_ALREADY_INITIALIZED;
	}

	if (!copy_string(s_integration.endpoint, sizeof(s_integration.endpoint),
			 config->endpoint) ||
	    !copy_string(s_integration.integration_id,
			 sizeof(s_integration.integration_id),
			 config->integration_id) ||
	    !copy_string(s_integration.credential,
			 sizeof(s_integration.credential),
			 config->credential) ||
	    !copy_string(s_integration.device_name,
			 sizeof(s_integration.device_name),
			 config->device_name != NULL &&
					 config->device_name[0] != '\0' ?
				 config->device_name :
				 config->integration_id)) {
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* The ThingsBoard client configuration buffers are smaller than the
	 * interface limits of the credential field; reject instead of silently
	 * truncating the endpoint, credential or identity. */
	if (strlen(s_integration.endpoint) >=
		    sizeof(client_config.server_url) ||
	    strlen(s_integration.credential) >=
		    sizeof(client_config.access_token) ||
	    strlen(s_integration.integration_id) >=
		    sizeof(client_config.client_id) ||
	    strlen(s_integration.device_name) >=
		    sizeof(client_config.device_name)) {
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	memset(&client_config, 0, sizeof(client_config));
	copy_field(client_config.server_url, sizeof(client_config.server_url),
		   s_integration.endpoint);
	copy_field(client_config.access_token,
		   sizeof(client_config.access_token),
		   s_integration.credential);
	copy_field(client_config.client_id, sizeof(client_config.client_id),
		   s_integration.integration_id);
	copy_field(client_config.device_name, sizeof(client_config.device_name),
		   s_integration.device_name);
	if (config->keepalive_sec != 0u) {
		client_config.keepalive_sec = config->keepalive_sec;
	}
	client_config.on_connect = tb_integration_on_connect;
	client_config.on_disconnect = tb_integration_on_disconnect;
	client_config.on_connect_failure = tb_integration_on_connect_failure;

	if (tb_client_init(&s_integration.client, &client_config) != 0 ||
	    s_integration.client == NULL) {
		reset_state();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	if (tb_client_connect(s_integration.client) != 0) {
		tb_client_deinit(s_integration.client);
		reset_state();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.initialized = true;
	s_integration.last_error = 0;
	update_command_subscription();

	osal_log_info("[tb-integration] initialized (id=%s)",
		      s_integration.integration_id);
	return HQ_INTEGRATION_OK;
}

void hq_integration_deinit(void)
{
	if (s_integration.client != NULL) {
		tb_client_deinit(s_integration.client);
	}
	reset_state();
}

hq_integration_result_t hq_integration_publish_state(const char *state_json)
{
	if (!s_integration.initialized || s_integration.client == NULL) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (state_json == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	update_command_subscription();

	if (!tb_client_is_connected(s_integration.client)) {
		s_integration.last_error = HQ_INTEGRATION_ERR_NOT_CONNECTED;
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	if (tb_telemetry_send_json(s_integration.client, state_json) != 0) {
		s_integration.last_error = HQ_INTEGRATION_ERR_TRANSPORT;
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.published_states++;
	s_integration.last_error = 0;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data)
{
	if (!s_integration.initialized || s_integration.client == NULL) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	s_integration.command_handler = handler;
	s_integration.command_user_data = handler != NULL ? user_data : NULL;
	update_command_subscription();

	if (handler != NULL && !s_integration.command_subscribed &&
	    tb_client_is_connected(s_integration.client)) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.last_error = 0;
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_publish_deferred_result(
	void *defer_token, hq_integration_command_result_t result,
	const char *response_json)
{
	(void)defer_token;
	(void)result;
	(void)response_json;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_status(hq_integration_status_t *out_status)
{
	if (out_status == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	memset(out_status, 0, sizeof(*out_status));
	out_status->initialized = s_integration.initialized;
	out_status->command_handler_set = s_integration.command_handler != NULL;
	out_status->last_error = s_integration.last_error;
	out_status->published_states = s_integration.published_states;
	out_status->received_commands = s_integration.received_commands;

	if (!s_integration.initialized || s_integration.client == NULL) {
		out_status->connection = HQ_INTEGRATION_CONNECTION_OFFLINE;
	} else if (tb_client_is_connected(s_integration.client)) {
		out_status->connection = HQ_INTEGRATION_CONNECTION_READY;
	} else {
		out_status->connection = HQ_INTEGRATION_CONNECTION_CONNECTING;
	}

	return HQ_INTEGRATION_OK;
}

/* Child devices need the ThingsBoard gateway MQTT API (connect/disconnect
 * child, per-child telemetry and RPC), which this adapter does not implement
 * yet (ARCH-22: Home Assistant only). */
hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child)
{
	(void)child;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	(void)device_id;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_set_child_online(const char *device_id, bool online)
{
	(void)device_id;
	(void)online;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id, const char *state_json)
{
	(void)device_id;
	(void)state_json;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	(void)handler;
	(void)user_data;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

/* Events, child events and the game-controller heartbeat belong to the hq/v1
 * Node-RED integration; ThingsBoard has no channel for them. */
hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json)
{
	(void)entity;
	(void)name;
	(void)data_json;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json)
{
	(void)device_id;
	(void)entity;
	(void)name;
	(void)data_json;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	(void)handler;
	(void)user_data;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_off_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
					void *user_data)
{
	(void)handler;
	(void)user_data;
	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}
