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
/*
 * The two halves of queueing a TPDO on the CAN receive task. claim() tells
 * whether @p node accepts frames and returns the generation to push under; a
 * reset between the two makes the pushed frame stale.
 */
bool er_gateway_child_frame_claim(const er_gateway_node_t *node,
				  unsigned int *generation);
void er_gateway_child_frame_push(er_gateway_node_t *node,
				 const hal_can_frame_t *frame,
				 unsigned int generation);
void er_gateway_child_on_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user);

/** The integration refused the child of @p node: free its slot and retry later. */
void er_gateway_node_refused(er_gateway_t *gw, er_gateway_node_t *node);

#ifdef __cplusplus
}
#endif

#endif /* ER_GATEWAY_CHILD_H */
