/**
 *******************************************************************************
 * @file    hq_cmd_tb.c
 * @brief   CLI commands for the broker integration (hq_integration.h)
 *
 * The command provider speaks only the integration-neutral API declared in
 * hq_integration.h: it configures the selected integration (ThingsBoard in
 * this profile), publishes state documents and subscribes to commands. No
 * integration-specific header is included here, so the same provider keeps
 * working when the profile selects another integration.
 *
 * This file is compiled into hq_cmd only when CONFIG_HQ_THINGSBOARD is
 * enabled; a core-only image contains no integration command.
 *******************************************************************************
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hq_cmd.h"
#include "hq_integration.h"

static char g_out[512];

static void print_line(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	(void)vsnprintf(g_out, sizeof(g_out), fmt, ap);
	va_end(ap);
	hq_cmd_print(g_out);
}

static const char *find_option_value(const char *args, const char *option)
{
	uint16_t count = hq_cmd_get_token_count(args);
	for (uint16_t i = 1; i <= count; ++i) {
		const char *tok = hq_cmd_get_token(args, i);
		if (tok && strcmp(tok, option) == 0) {
			if (i < count) {
				return hq_cmd_get_token(args,
							(uint16_t)(i + 1));
			}
			return NULL;
		}
	}
	return NULL;
}

static bool has_option(const char *args, const char *option)
{
	return hq_cmd_find_token(args, option) != 0;
}

static const char *connection_name(hq_integration_connection_t connection)
{
	switch (connection) {
	case HQ_INTEGRATION_CONNECTION_OFFLINE:
		return "offline";
	case HQ_INTEGRATION_CONNECTION_CONNECTING:
		return "connecting";
	case HQ_INTEGRATION_CONNECTION_SYNCHRONIZING:
		return "synchronizing";
	case HQ_INTEGRATION_CONNECTION_READY:
		return "ready";
	default:
		return "unknown";
	}
}

/* ── Help ────────────────────────────────────────────────────────────── */

static void cmd_help(void)
{
	hq_cmd_print("Integration commands (hq_integration.h):");
	hq_cmd_print(
		"  tb --connect --url <endpoint> [--token <credential>] [--id <integration-id>]");
	hq_cmd_print("  tb --disconnect");
	hq_cmd_print("  tb --status");
	hq_cmd_print("");
	hq_cmd_print("  tb --state <json>");
	hq_cmd_print(
		"  tb --telemetry <key> <value> [--type int|double|bool|str]");
	hq_cmd_print("  tb --telemetry-json <json>");
	hq_cmd_print("  tb --attr <key> <value> [--type int|double|bool|str]");
	hq_cmd_print("  tb --attr-json <json>");
	hq_cmd_print(
		"      (a state document; the integration chooses its channel)");
	hq_cmd_print("");
	hq_cmd_print(
		"  tb --rpc-subscribe         Receive integration commands");
	hq_cmd_print("  tb --rpc-unsubscribe");
}

/* ── Connect / Disconnect ────────────────────────────────────────────── */

static void cmd_connect(const char *args)
{
	const char *endpoint = find_option_value(args, "--url");
	const char *credential = find_option_value(args, "--token");
	const char *integration_id = find_option_value(args, "--id");
	hq_integration_config_t config;
	hq_integration_result_t result;

	if (!endpoint) {
		hq_cmd_print(
			"Usage: tb --connect --url <endpoint> [--token <credential>] [--id <integration-id>]");
		return;
	}

	memset(&config, 0, sizeof(config));
	config.endpoint = endpoint;
	config.integration_id = integration_id ? integration_id : "hq_cmd";
	config.credential = credential;
	config.device_name = "cli_device";

	result = hq_integration_init(&config);
	if (result != HQ_INTEGRATION_OK) {
		print_line("Integration init failed (error=%d).", (int)result);
		return;
	}

	print_line("Integration initialized (endpoint=%s).", endpoint);
}

static void cmd_disconnect(void)
{
	hq_integration_deinit();
	hq_cmd_print("Integration stopped.");
}

static void cmd_status(void)
{
	hq_integration_status_t status;

	if (hq_integration_status(&status) != HQ_INTEGRATION_OK) {
		hq_cmd_print("Cannot query integration status.");
		return;
	}

	print_line("Integration: %s (initialized=%s, command handler=%s)",
		   connection_name(status.connection),
		   status.initialized ? "yes" : "no",
		   status.command_handler_set ? "yes" : "no");
	print_line(
		"Published states: %u, received commands: %u, last error: %d",
		(unsigned)status.published_states,
		(unsigned)status.received_commands, (int)status.last_error);
}

/* ── State publication ───────────────────────────────────────────────── */

static void publish_state_document(const char *json, const char *label)
{
	hq_integration_result_t result = hq_integration_publish_state(json);

	if (result == HQ_INTEGRATION_OK) {
		print_line("%s published.", label);
	} else {
		print_line("%s publication failed (error=%d).", label,
			   (int)result);
	}
}

static void cmd_state(const char *args)
{
	const char *json = find_option_value(args, "--state");

	if (!json) {
		hq_cmd_print("Usage: tb --state <json>");
		return;
	}
	publish_state_document(json, "State");
}

static void cmd_telemetry_json(const char *args)
{
	const char *json = find_option_value(args, "--telemetry-json");

	if (!json) {
		hq_cmd_print("Usage: tb --telemetry-json <json>");
		return;
	}
	publish_state_document(json, "State document");
}

static void cmd_attr_json(const char *args)
{
	const char *json = find_option_value(args, "--attr-json");

	if (!json) {
		hq_cmd_print("Usage: tb --attr-json <json>");
		return;
	}
	publish_state_document(json, "State document");
}

/* ── Type detection / parsing helpers ────────────────────────────────── */

typedef enum {
	VAL_TYPE_STR,
	VAL_TYPE_INT,
	VAL_TYPE_DOUBLE,
	VAL_TYPE_BOOL,
} val_type_t;

static val_type_t detect_type(const char *value)
{
	char *end = NULL;

	if (strcmp(value, "true") == 0 || strcmp(value, "false") == 0) {
		return VAL_TYPE_BOOL;
	}

	(void)strtol(value, &end, 10);
	if (*end == '\0' && end != value) {
		return VAL_TYPE_INT;
	}
	(void)strtod(value, &end);
	if (*end == '\0' && end != value) {
		return VAL_TYPE_DOUBLE;
	}

	return VAL_TYPE_STR;
}

static val_type_t parse_type_option(const char *args)
{
	const char *type_str = find_option_value(args, "--type");
	if (type_str == NULL) {
		return VAL_TYPE_STR; /* marker for "auto-detect" */
	}
	if (strcmp(type_str, "int") == 0)
		return VAL_TYPE_INT;
	if (strcmp(type_str, "double") == 0)
		return VAL_TYPE_DOUBLE;
	if (strcmp(type_str, "bool") == 0)
		return VAL_TYPE_BOOL;
	return VAL_TYPE_STR;
}

/**
 * Append @p value to @p out as a JSON string literal (quotes included).
 * Returns false when the buffer is too small.
 */
static bool append_json_string(char *out, size_t capacity, size_t *used,
			       const char *value)
{
	size_t needed = 3u; /* two quotes + NUL */
	const char *cursor;

	for (cursor = value; *cursor != '\0'; ++cursor) {
		needed += (*cursor == '"' || *cursor == '\\') ? 2u : 1u;
	}
	if (*used + needed > capacity) {
		return false;
	}

	out[(*used)++] = '"';
	for (cursor = value; *cursor != '\0'; ++cursor) {
		if (*cursor == '"' || *cursor == '\\') {
			out[(*used)++] = '\\';
		}
		out[(*used)++] = *cursor;
	}
	out[(*used)++] = '"';
	out[*used] = '\0';
	return true;
}

static void cmd_key_value(const char *args, const char *option,
			  const char *label)
{
	uint16_t pos = hq_cmd_find_token(args, option);
	val_type_t type;
	char document[256];
	/* The closing brace and the NUL terminator are appended last, so the
	 * document body may use everything but those two bytes. */
	const size_t capacity = sizeof(document) - 2u;
	size_t used;
	const char *key;
	const char *value;

	if (pos == 0)
		return;

	key = hq_cmd_get_token(args, (uint16_t)(pos + 1));
	value = hq_cmd_get_token(args, (uint16_t)(pos + 2));

	if (!key || !value || strncmp(key, "--", 2) == 0) {
		print_line(
			"Usage: tb %s <key> <value> [--type int|double|bool|str]",
			option);
		return;
	}

	type = find_option_value(args, "--type") ? parse_type_option(args) :
						   detect_type(value);

	used = 0;
	document[used++] = '{';
	if (!append_json_string(document, capacity, &used, key)) {
		hq_cmd_print("Key too long.");
		return;
	}
	document[used++] = ':';

	switch (type) {
	case VAL_TYPE_INT:
	case VAL_TYPE_DOUBLE:
	case VAL_TYPE_BOOL: {
		const char *literal = type == VAL_TYPE_BOOL ?
					      (strcmp(value, "true") == 0 ?
						       "true" :
						       "false") :
					      value;
		int written = snprintf(document + used, capacity - used, "%s",
				       literal);
		if (written < 0 || (size_t)written >= capacity - used) {
			hq_cmd_print("Value too long.");
			return;
		}
		used += (size_t)written;
		break;
	}
	case VAL_TYPE_STR:
	default:
		if (!append_json_string(document, capacity, &used, value)) {
			hq_cmd_print("Value too long.");
			return;
		}
		break;
	}

	document[used++] = '}';
	document[used] = '\0';
	publish_state_document(document, label);
}

static void cmd_telemetry(const char *args)
{
	cmd_key_value(args, "--telemetry", "State");
}

static void cmd_attr(const char *args)
{
	cmd_key_value(args, "--attr", "State document");
}

/* ── Commands from the integration ───────────────────────────────────── */

static hq_integration_command_result_t
cli_command_handler(const hq_integration_command_t *command,
		    char *response_json, size_t response_size, void *user_data)
{
	(void)user_data;

	print_line("Command [%s] (request=%u): %s", command->name,
		   (unsigned)command->request_id,
		   command->payload_json ? command->payload_json : "{}");
	(void)snprintf(response_json, response_size, "{}");
	return HQ_INTEGRATION_COMMAND_ACCEPTED;
}

static void cmd_rpc_subscribe(void)
{
	hq_integration_result_t result =
		hq_integration_on_command(cli_command_handler, NULL);

	if (result == HQ_INTEGRATION_OK) {
		hq_cmd_print("Subscribed to integration commands.");
	} else {
		print_line(
			"Failed to subscribe to integration commands (error=%d).",
			(int)result);
	}
}

static void cmd_rpc_unsubscribe(void)
{
	hq_integration_result_t result = hq_integration_on_command(NULL, NULL);

	if (result == HQ_INTEGRATION_OK) {
		hq_cmd_print("Unsubscribed from integration commands.");
	} else {
		print_line("Failed to unsubscribe (error=%d).", (int)result);
	}
}

/* ── Main handler ────────────────────────────────────────────────────── */

static void hq_cmd_tb_handler(hq_cmd_cli_t *cli, char *args, void *context)
{
	(void)cli;
	(void)context;

	if (args == NULL || hq_cmd_get_token_count(args) == 0 ||
	    has_option(args, "--help") || has_option(args, "help")) {
		cmd_help();
		return;
	}

	if (has_option(args, "--connect")) {
		cmd_connect(args);
	} else if (has_option(args, "--disconnect")) {
		cmd_disconnect();
	} else if (has_option(args, "--status")) {
		cmd_status();
	} else if (has_option(args, "--state")) {
		cmd_state(args);
	} else if (has_option(args, "--telemetry-json")) {
		cmd_telemetry_json(args);
	} else if (has_option(args, "--telemetry")) {
		cmd_telemetry(args);
	} else if (has_option(args, "--attr-json")) {
		cmd_attr_json(args);
	} else if (has_option(args, "--attr")) {
		cmd_attr(args);
	} else if (has_option(args, "--rpc-subscribe")) {
		cmd_rpc_subscribe();
	} else if (has_option(args, "--rpc-unsubscribe")) {
		cmd_rpc_unsubscribe();
	} else {
		hq_cmd_print("Unknown option. Type 'tb' for help.");
	}
}

void hq_cmd_tb_register(void)
{
	hq_cmd_binding_t binding = {
		.name = "tb",
		.help = "Broker integration (type 'tb' for sub-commands)",
		.tokenize_args = true,
		.context = NULL,
		.handler = hq_cmd_tb_handler,
	};

	(void)hq_cmd_register(&binding);
}
