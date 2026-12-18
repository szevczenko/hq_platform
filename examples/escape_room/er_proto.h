/**
 * @file er_proto.h
 * @brief Provisional CAN message layout of the escape-room reference.
 *
 * Everything that defines a byte on the wire lives in er_proto.c and this
 * header, so the CANopen work (ARCH-13) replaces exactly one source file. It
 * is deliberately not a protocol: four message kinds, classic frames, 11-bit
 * identifiers, no acknowledgements, no segmentation.
 *
 *   id                 direction      data
 *   0x100              gateway -> all game-master heartbeat: [seq]
 *   0x180 + node_id    node -> gw     status: [state, solve_reason,
 *                                              attempts lo, attempts hi, flags]
 *   0x200 + node_id    gw -> node     command: [command]
 *
 * node_id is 1..ER_NODE_ID_MAX. Status carries the numeric values of
 * hq_puzzle_state_t and hq_puzzle_solve_reason_t. flags bit 0 is set when the
 * node's fail-safe policy has fired.
 */

#ifndef ER_PROTO_H
#define ER_PROTO_H

#include <stdbool.h>
#include <stdint.h>

#include "hal_can.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER_ID_GM_HEARTBEAT 0x100u
#define ER_ID_NODE_STATUS_BASE 0x180u
#define ER_ID_NODE_COMMAND_BASE 0x200u
#define ER_NODE_ID_MAX 31u

#define ER_STATUS_FLAG_FAILSAFE 0x01u

typedef enum er_command {
	ER_CMD_START = 1,
	ER_CMD_STOP = 2,
	ER_CMD_RESET = 3,
	ER_CMD_SOLVE = 4, /**< Solve on behalf of the game master. */
} er_command_t;

typedef struct er_status {
	uint8_t state; /**< hq_puzzle_state_t */
	uint8_t solve_reason; /**< hq_puzzle_solve_reason_t */
	uint16_t attempts;
	uint8_t flags;
} er_status_t;

void er_proto_encode_heartbeat(hal_can_frame_t *frame, uint8_t seq);
bool er_proto_decode_heartbeat(const hal_can_frame_t *frame, uint8_t *seq);

void er_proto_encode_status(hal_can_frame_t *frame, uint8_t node_id,
			    const er_status_t *status);
/** @return the node id, or 0 when @p frame is not a status frame. */
uint8_t er_proto_decode_status(const hal_can_frame_t *frame,
			       er_status_t *status);

void er_proto_encode_command(hal_can_frame_t *frame, uint8_t node_id,
			     er_command_t command);
/** @return true for a command frame addressed to @p node_id. */
bool er_proto_decode_command(const hal_can_frame_t *frame, uint8_t node_id,
			     er_command_t *command);

#ifdef __cplusplus
}
#endif

#endif /* ER_PROTO_H */
