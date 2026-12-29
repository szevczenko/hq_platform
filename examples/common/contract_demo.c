/*
 * contract_demo - a consumer of the C header generated from a device contract.
 *
 * The header is not part of the repository: tools/codegen/generate.py writes it
 * into the build directory (see cmake/codegen.cmake) from
 * contracts/devices/puzzle_rfid.yaml and contracts/mqtt.asyncapi.yaml. This demo
 * is the compile-time proof that the generated identifiers and the metadata
 * skeleton are valid C, and it shows how the metadata feeds the device
 * information document of hq_app_services.
 *
 * Run: build/examples/contract_demo
 */

#include <stdio.h>
#include <string.h>

#include "hq_contract_puzzle_rfid.h"
#include "hq_device_info.h"

static void print_state(const hq_contract_puzzle_rfid_state_meta_t *state)
{
	const char *type = hq_contract_puzzle_rfid_value_type_name(state->type);

	if (state->unit != NULL) {
		printf("    state %-12s %-6s [%s]\n", state->id, type,
		       state->unit);
	} else if (state->values != NULL) {
		printf("    state %-12s %-6s {%s}\n", state->id, type,
		       state->values);
	} else {
		printf("    state %-12s %s\n", state->id, type);
	}
}

static void print_entities(const hq_contract_puzzle_rfid_meta_t *meta)
{
	size_t entity_index;

	printf("entities (%u):\n", (unsigned)meta->entity_count);
	for (entity_index = 0u; entity_index < meta->entity_count;
	     entity_index++) {
		const hq_contract_puzzle_rfid_entity_meta_t *entity =
			&meta->entities[entity_index];
		size_t index;

		printf("  %s '%s'\n", entity->id, entity->name);
		for (index = 0u; index < entity->state_count; index++) {
			print_state(&meta->state[entity->state_offset + index]);
		}
		for (index = 0u; index < entity->event_count; index++) {
			printf("    event %s\n",
			       meta->events[entity->event_offset + index].name);
		}
	}
}

static void print_commands(const hq_contract_puzzle_rfid_meta_t *meta)
{
	size_t index;

	printf("commands (%u):\n", (unsigned)meta->command_count);
	for (index = 0u; index < meta->command_count; index++) {
		const hq_contract_puzzle_rfid_command_meta_t *command =
			&meta->commands[index];

		printf("  %-8s %u parameter(s): %s\n", command->id,
		       (unsigned)command->param_count, command->description);
	}
}

static void print_parameters(const hq_contract_puzzle_rfid_meta_t *meta)
{
	size_t index;

	printf("parameters (%u):\n", (unsigned)meta->parameter_count);
	for (index = 0u; index < meta->parameter_count; index++) {
		const hq_contract_puzzle_rfid_parameter_meta_t *parameter =
			&meta->parameters[index];

		if (parameter->unit != NULL) {
			printf("  %-16s %-6s [%s]\n", parameter->id,
			       hq_contract_puzzle_rfid_value_type_name(
				       parameter->type),
			       parameter->unit);
		} else {
			printf("  %-16s %s\n", parameter->id,
			       hq_contract_puzzle_rfid_value_type_name(
				       parameter->type));
		}
	}
}

static void print_topics(void)
{
	const hq_mqtt_topic_meta_t *topics;
	size_t count = 0u;
	size_t index;

	topics = hq_mqtt_topic_table(&count);
	printf("topics (%u of %u):\n", (unsigned)count,
	       (unsigned)HQ_MQTT_TOPIC_COUNT);
	for (index = 0u; index < count; index++) {
		printf("  %-24s qos=%u retained=%s %s\n", topics[index].name,
		       topics[index].qos, topics[index].retained ? "yes" : "no",
		       topics[index].topic);
	}
}

int main(void)
{
	const hq_contract_puzzle_rfid_meta_t *meta =
		hq_contract_puzzle_rfid_meta();
	hq_device_info_t info;

	printf("contract %s '%s' schema %u profile %s\n", meta->id, meta->name,
	       meta->schema_version, meta->profile);
	printf("description: %s\n", HQ_CONTRACT_PUZZLE_RFID_DESCRIPTION);

	print_entities(meta);
	print_commands(meta);
	print_parameters(meta);
	print_topics();

	/* The generated identifiers seed the device information document. */
	memset(&info, 0, sizeof(info));
	info.schema_version = HQ_DEVICE_INFO_SCHEMA_VERSION;
	(void)snprintf(info.product, sizeof(info.product), "%s",
		       HQ_CONTRACT_PUZZLE_RFID_ID);
	(void)snprintf(info.integration_id, sizeof(info.integration_id),
		       "%s_%s", HQ_CONTRACT_PUZZLE_RFID_ID,
		       HQ_CONTRACT_PUZZLE_RFID_PROFILE);
	printf("device info: product=%s integration_id=%s\n", info.product,
	       info.integration_id);

	/* Contract constants a transport needs without parsing the metadata. */
	printf("timeout_ms default=%u range=%u..%u, solve reason default=%s\n",
	       (unsigned)HQ_CONTRACT_PUZZLE_RFID_PARAM_TIMEOUT_MS_DEFAULT,
	       (unsigned)HQ_CONTRACT_PUZZLE_RFID_PARAM_TIMEOUT_MS_MIN,
	       (unsigned)HQ_CONTRACT_PUZZLE_RFID_PARAM_TIMEOUT_MS_MAX,
	       HQ_CONTRACT_PUZZLE_RFID_CMD_PUZZLE_SOLVE_PARAM_REASON_DEFAULT_NAME);
	return 0;
}
