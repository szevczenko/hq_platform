#ifndef ER_GATEWAY_COMMAND_H
#define ER_GATEWAY_COMMAND_H

#include "er_gateway.h"

#ifdef __cplusplus
extern "C" {
#endif

void er_gateway_command_init_node(er_gateway_node_t *node);
void er_gateway_command_reset(er_gateway_t *gw, er_gateway_node_t *node);
/** Write the game state to the node again. */
void er_gateway_command_resync(er_gateway_t *gw, er_gateway_node_t *node);
bool er_gateway_command_step(er_gateway_t *gw, er_gateway_node_t *node,
			     uint32_t elapsed_us, bool online);
hq_entity_status_t er_gateway_command_attach_entity(er_gateway_t *gw);
void er_gateway_command_detach_entity(er_gateway_t *gw);
hq_integration_command_result_t
er_gateway_on_child_command(const char *device_id,
			    const hq_integration_command_t *command,
			    char *response_json, size_t response_size,
			    void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* ER_GATEWAY_COMMAND_H */
