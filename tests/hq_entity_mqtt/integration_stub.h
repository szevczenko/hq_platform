#ifndef HQ_ENTITY_MQTT_INTEGRATION_STUB_H
#define HQ_ENTITY_MQTT_INTEGRATION_STUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_integration.h"

#define STUB_MAX_PUBLICATIONS 16u
#define STUB_MAX_TOKENS 32u
#define STUB_EVENT_DATA_MAX_BYTES 512u

typedef struct {
	bool used;
	char id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char device_type[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char contract_rev[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char fw_version[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char meta_entities_json[HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	size_t entity_count;
	bool unsupported;
	bool revision_mismatch;
	bool online;
	unsigned int online_updates;
	uint32_t event_seq;
} hq_integration_stub_child_t;

typedef struct {
	hq_integration_command_fn_t command_handler;
	void *command_user;
	hq_integration_child_command_fn_t child_command_handler;
	void *child_command_user;
	unsigned int child_command_registrations;
	hq_integration_heartbeat_fn_t
		heartbeat_handlers[HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX];
	void *heartbeat_users[HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX];
	unsigned int command_registrations;
	unsigned int heartbeat_registrations;
	hq_integration_command_result_t last_callback_result;
	char callback_response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];

	char states[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	size_t state_count;
	int state_failures_left;

	char event_entities[STUB_MAX_PUBLICATIONS][41];
	char event_names[STUB_MAX_PUBLICATIONS][49];
	char event_data[STUB_MAX_PUBLICATIONS][STUB_EVENT_DATA_MAX_BYTES];
	bool event_has_data[STUB_MAX_PUBLICATIONS];
	size_t event_count;
	int event_failures_left;

	hq_integration_stub_child_t children[HQ_INTEGRATION_CHILDREN_MAX];
	size_t child_count;
	int child_add_failures_left;
	int child_online_failures_left;
	char child_state_ids[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char child_states[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	size_t child_state_count;
	int child_state_failures_left;
	char child_event_ids[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char child_event_entities[STUB_MAX_PUBLICATIONS][41];
	char child_event_names[STUB_MAX_PUBLICATIONS][49];
	char child_event_data[STUB_MAX_PUBLICATIONS][STUB_EVENT_DATA_MAX_BYTES];
	bool child_event_has_data[STUB_MAX_PUBLICATIONS];
	uint32_t child_event_seq[STUB_MAX_PUBLICATIONS];
	size_t child_event_count;
	int child_event_failures_left;

	void *tokens[STUB_MAX_TOKENS];
	bool token_active[STUB_MAX_TOKENS];
	size_t next_token;
	hq_integration_command_result_t result_outcomes[STUB_MAX_PUBLICATIONS];
	char result_responses[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	size_t result_count;
	/** Deferred results refused as a lost session; the token stays valid. */
	int result_failures_left;
} hq_integration_stub_t;

extern hq_integration_stub_t hq_integration_stub;

void integration_stub_reset(void);
hq_integration_stub_child_t *integration_stub_find_child(const char *device_id);
hq_integration_command_result_t
integration_stub_deliver_command(const char *name, const char *payload_json);
hq_integration_command_result_t
integration_stub_deliver_child_command(const char *device_id, const char *name,
				       const char *payload_json);
void integration_stub_deliver_heartbeat(uint32_t seq);

#endif /* HQ_ENTITY_MQTT_INTEGRATION_STUB_H */
