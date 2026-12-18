/**
 * @file er_node.h
 * @brief Escape-room puzzle node: one GPIO-input puzzle, a heartbeat
 *        supervision and a CAN link.
 *
 * CANopen: the node is a CANopenNode device (hq_canopen) with the object
 * dictionary of canopen/OD.c. The status is TPDO1 (0x180 + id), the command
 * RPDO1 (0x200 + id), the node announces itself with a boot-up message and
 * heartbeat, and waits in pre-operational until the gateway sends NMT start.
 * One node per process: the object dictionary is global.
 *
 * Threading: the CAN receive callbacks only record what arrived (atomics).
 * Everything that touches the puzzle and the liveness logic runs inside
 * er_node_step(), which the owner calls from one task every few milliseconds.
 *
 * Supervision: the game-master heartbeat is counted only while the puzzle is
 * ACTIVE. A node that has not been started cannot time out, and a node that
 * boots before the gateway does not unlock anything. When the heartbeat is
 * missing for heartbeat_timeout_ms while ACTIVE, the node applies its
 * policy and reports the failsafe flag. FAIL_SAFE solves the puzzle through
 * hq_puzzle_on_failsafe() (the lock is released). FAIL_SECURE keeps the puzzle
 * ACTIVE, i.e. locked, and only reports the flag. Commands are applied in
 * arrival order (ring of ER_NODE_CMD_RING; the oldest is dropped when full).
 */

#ifndef ER_NODE_H
#define ER_NODE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "CANopen.h"
#include "er_proto.h"
#include "hq_can.h"
#include "hq_puzzle_gpio_input.h"
#include "hq_liveness.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER_NODE_CMD_RING 16u

typedef struct er_node_config {
	hq_can_t *can; /**< Started instance; the node subscribes to it. */
	uint8_t node_id; /**< 1 .. ER_NODE_ID_MAX */
	hq_puzzle_gpio_input_level_fn read_level;
	void *read_level_context;
	bool active_level; /**< Level that solves the puzzle. */
	uint32_t heartbeat_timeout_ms; /**< 0: HQ_LIVENESS_DEFAULT_TIMEOUT_MS */
	uint32_t status_period_ms; /**< TPDO1 event timer; 0: 1000 */
	hq_liveness_policy_t policy;
	uint32_t (*now_ms)(void *context); /**< Optional clock; default OSAL. Called from the stepping task only. */
	void *now_ms_context;
} er_node_config_t;

typedef struct er_node {
	er_node_config_t config;
	char puzzle_id[16]; /* the puzzle descriptor keeps a pointer to it */
	hq_puzzle_gpio_input_t puzzle;
	hq_liveness_t liveness;
	hq_liveness_clock_t clock;
	hq_can_consumer_t heartbeat_consumer;
	CO_t *co; /* CANopenNode instance; one per process (global OD) */
	OD_extension_t command_extension;
	uint32_t last_step_ms;
	bool stepped;
	/* Single-producer (CAN task) single-consumer (step) command ring. */
	atomic_uint cmd_head;
	atomic_uint cmd_tail;
	uint8_t cmd_ring[ER_NODE_CMD_RING];
	atomic_bool heartbeat_seen;
	bool failsafe_latched;
	bool status_sent;
	er_status_t last_status;
	bool initialized;
} er_node_t;

/** Prepare the node, apply the default puzzle configuration, subscribe. */
bool er_node_init(er_node_t *node, const er_node_config_t *config);
void er_node_deinit(er_node_t *node);

/**
 * Process received commands and heartbeats, sample the input, run the
 * supervision, and send a status frame on change and periodically.
 */
void er_node_step(er_node_t *node);

/** Current status as it would be sent. */
void er_node_get_status(const er_node_t *node, er_status_t *status);

#ifdef __cplusplus
}
#endif

#endif /* ER_NODE_H */
