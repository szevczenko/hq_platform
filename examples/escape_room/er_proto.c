#include "er_proto.h"

#include <string.h>

static void frame_init(hal_can_frame_t *frame, uint32_t id, uint8_t len)
{
	memset(frame, 0, sizeof(*frame));
	frame->id = id;
	frame->len = len;
}

void er_proto_encode_heartbeat(hal_can_frame_t *frame)
{
	frame_init(frame, ER_ID_HEARTBEAT_BASE + ER_GM_NODE_ID, 1);
	frame->data[0] = ER_NMT_OPERATIONAL;
}

bool er_proto_decode_heartbeat(const hal_can_frame_t *frame)
{
	return !frame->extended && !frame->remote &&
	       frame->id == ER_ID_HEARTBEAT_BASE + ER_GM_NODE_ID &&
	       frame->len >= 1;
}

void er_proto_encode_nmt(hal_can_frame_t *frame, uint8_t command,
			 uint8_t node_id)
{
	frame_init(frame, ER_ID_NMT, 2);
	frame->data[0] = command;
	frame->data[1] = node_id;
}

bool er_proto_decode_node_heartbeat(const hal_can_frame_t *frame,
				    uint8_t *node_id, uint8_t *nmt_state)
{
	if (frame->extended || frame->remote || frame->len < 1 ||
	    frame->id <= ER_ID_HEARTBEAT_BASE ||
	    frame->id > ER_ID_HEARTBEAT_BASE + ER_NODE_ID_MAX) {
		return false;
	}
	*node_id = (uint8_t)(frame->id - ER_ID_HEARTBEAT_BASE);
	*nmt_state = frame->data[0];
	return true;
}

void er_proto_encode_status(hal_can_frame_t *frame, uint8_t node_id,
			    const er_status_t *status)
{
	frame_init(frame, ER_ID_NODE_STATUS_BASE + node_id, 5);
	frame->data[0] = status->state;
	frame->data[1] = status->solve_reason;
	frame->data[2] = (uint8_t)(status->attempts & 0xffu);
	frame->data[3] = (uint8_t)(status->attempts >> 8);
	frame->data[4] = status->flags;
}

uint8_t er_proto_decode_status(const hal_can_frame_t *frame,
			       er_status_t *status)
{
	uint32_t node_id;

	if (frame->extended || frame->remote || frame->len < 5 ||
	    frame->id <= ER_ID_NODE_STATUS_BASE ||
	    frame->id > ER_ID_NODE_STATUS_BASE + ER_NODE_ID_MAX) {
		return 0;
	}
	node_id = frame->id - ER_ID_NODE_STATUS_BASE;
	status->state = frame->data[0];
	status->solve_reason = frame->data[1];
	status->attempts =
		(uint16_t)(frame->data[2] | ((uint16_t)frame->data[3] << 8));
	status->flags = frame->data[4];
	return (uint8_t)node_id;
}

void er_proto_encode_command(hal_can_frame_t *frame, uint8_t node_id,
			     er_command_t command)
{
	frame_init(frame, ER_ID_NODE_COMMAND_BASE + node_id, 1);
	frame->data[0] = (uint8_t)command;
}

bool er_proto_decode_command(const hal_can_frame_t *frame, uint8_t node_id,
			     er_command_t *command)
{
	if (frame->extended || frame->remote || frame->len < 1 ||
	    frame->id != ER_ID_NODE_COMMAND_BASE + node_id ||
	    frame->data[0] < ER_CMD_START || frame->data[0] > ER_CMD_SOLVE) {
		return false;
	}
	*command = (er_command_t)frame->data[0];
	return true;
}
