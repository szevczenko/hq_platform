#ifndef HQ_ENTITY_MQTT_INTEGRATION_STUB_H
#define HQ_ENTITY_MQTT_INTEGRATION_STUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_entity_mqtt.h"

#define STUB_MAX_PUBLICATIONS 16u
#define STUB_MAX_TOKENS 32u

typedef struct {
	hq_integration_command_fn_t command_handler;
	void *command_user;
	hq_integration_heartbeat_fn_t heartbeat_handler;
	void *heartbeat_user;
	unsigned int command_registrations;
	unsigned int heartbeat_registrations;
	hq_integration_command_result_t last_callback_result;
	char callback_response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];

	char states[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	size_t state_count;
	int state_failures_left;

	char event_entities[STUB_MAX_PUBLICATIONS][41];
	char event_names[STUB_MAX_PUBLICATIONS][49];
	char event_data[STUB_MAX_PUBLICATIONS][HQ_ENTITY_MQTT_EVENT_DATA_MAX_BYTES];
	bool event_has_data[STUB_MAX_PUBLICATIONS];
	size_t event_count;
	int event_failures_left;

	void *tokens[STUB_MAX_TOKENS];
	bool token_active[STUB_MAX_TOKENS];
	size_t next_token;
	hq_integration_command_result_t result_outcomes[STUB_MAX_PUBLICATIONS];
	char result_responses[STUB_MAX_PUBLICATIONS][HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	size_t result_count;
} hq_integration_stub_t;

extern hq_integration_stub_t hq_integration_stub;

void integration_stub_reset(void);
hq_integration_command_result_t
integration_stub_deliver_command(const char *name, const char *payload_json);
void integration_stub_deliver_heartbeat(uint32_t seq);

#endif /* HQ_ENTITY_MQTT_INTEGRATION_STUB_H */
