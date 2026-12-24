/**
 * @file er_proto.h
 * @brief Shared CANopen NMT and heartbeat helpers for the entity gateway.
 *
 * Entity state, events, commands and parameters use the generated CANopen
 * object dictionary and gateway tables, not fixed application PDO payloads.
 */

#ifndef ER_PROTO_H
#define ER_PROTO_H

#include <stdbool.h>
#include <stdint.h>

#include "hq_can.h"

#ifdef __cplusplus
extern "C" {
#endif

/* CANopen (CiA 301) COB-IDs shared by the gateway and its nodes. */
#define ER_ID_NMT 0x000u
#define ER_ID_HEARTBEAT_BASE 0x700u /* NMT error control: boot-up/heartbeat */
#define ER_NODE_ID_MAX 31u
/** CANopen node id of the game master (heartbeat producer). */
#define ER_GM_NODE_ID 100u

/* NMT states as they appear in a heartbeat, and the NMT commands. */
#define ER_NMT_BOOTUP 0x00u
#define ER_NMT_STOPPED 0x04u
#define ER_NMT_OPERATIONAL 0x05u
#define ER_NMT_PRE_OPERATIONAL 0x7Fu
#define ER_NMT_CMD_START 0x01u

/** Game-master heartbeat: the CANopen heartbeat of ER_GM_NODE_ID, operational. */
void er_proto_encode_heartbeat(hal_can_frame_t *frame);
bool er_proto_decode_heartbeat(const hal_can_frame_t *frame);

/** NMT command to one node (0: all nodes). */
void er_proto_encode_nmt(hal_can_frame_t *frame, uint8_t command,
			 uint8_t node_id);
/** Heartbeat or boot-up of a CAN node: its id and NMT state. */
bool er_proto_decode_node_heartbeat(const hal_can_frame_t *frame,
				    uint8_t *node_id, uint8_t *nmt_state);

#ifdef __cplusplus
}
#endif

#endif /* ER_PROTO_H */
