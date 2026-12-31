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
