#ifndef ER_GATEWAY_CHILD_H
#define ER_GATEWAY_CHILD_H

#include "er_gateway.h"

#ifdef __cplusplus
extern "C" {
#endif

void er_gateway_child_init_node(er_gateway_node_t *node);
void er_gateway_child_reset(er_gateway_t *gw, er_gateway_node_t *node);
void er_gateway_child_identified(er_gateway_t *gw, er_gateway_node_t *node);
void er_gateway_child_step(er_gateway_t *gw, er_gateway_node_t *node,
			   uint32_t now, uint32_t elapsed_us);
void er_gateway_child_on_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user);

/** The integration refused the child of @p node: free its slot and retry later. */
void er_gateway_node_refused(er_gateway_t *gw, er_gateway_node_t *node);

#ifdef __cplusplus
}
#endif

#endif /* ER_GATEWAY_CHILD_H */
