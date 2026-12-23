#include "er_gateway.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "hq_puzzle.h"
#include "osal_task.h"

#define ER_GATEWAY_DEFAULT_HEARTBEAT_PERIOD_MS 200u
#define ER_GATEWAY_DEFAULT_NODE_TIMEOUT_MS 3000u
#define ER_GATEWAY_TX_TIMEOUT_MS 20u

/*
 * packed node status: state | reason << 8 | attempts << 16 | flags << 32 |
 * seen << 40. A zero word means "no status received yet".
 */
#define PACK_SEEN (1ull << 40)

#define ER_EVT_SOLVED 0x01u
#define ER_EVT_FAULT 0x02u
#define ER_EVT_ATTEMPT 0x04u

static uint32_t osal_now_ms(void *context)
{
	(void)context;
	return osal_task_get_time_ms();
}

static uint32_t gw_now(const er_gateway_t *gw)
{
	return gw->config.now_ms(gw->config.now_ms_context);
}

/* Elapsed time; a timestamp taken after @p now (another task) counts as 0. */
static uint32_t elapsed_ms(uint32_t now, uint32_t then)
{
	uint32_t d = now - then;

	return (int32_t)d < 0 ? 0u : d;
}

static uint64_t pack_status(const er_status_t *s)
{
	return (uint64_t)s->state | ((uint64_t)s->solve_reason << 8) |
	       ((uint64_t)s->attempts << 16) | ((uint64_t)s->flags << 32) |
	       PACK_SEEN;
}

static void unpack_status(uint64_t word, er_status_t *s)
{
	s->state = (uint8_t)(word & 0xffu);
	s->solve_reason = (uint8_t)((word >> 8) & 0xffu);
	s->attempts = (uint16_t)((word >> 16) & 0xffffu);
	s->flags = (uint8_t)((word >> 32) & 0xffu);
}

static void on_status_frame(hq_can_t *can, const hal_can_frame_t *frame,
			    void *user)
{
	er_gateway_t *gw = user;
	er_status_t status;
	uint8_t node_id;

	(void)can;
	node_id = er_proto_decode_status(frame, &status);
	if (node_id == 0) {
		return;
	}
	atomic_store(&gw->nodes[node_id].last_seen_ms, gw_now(gw));
	atomic_store(&gw->nodes[node_id].packed, pack_status(&status));
}

/* Boot-up and heartbeat of a puzzle node: remembered for step(), which starts
 * a node that waits in pre-operational (NMT start). */
static void on_node_heartbeat(hq_can_t *can, const hal_can_frame_t *frame,
			      void *user)
{
	er_gateway_t *gw = user;
	uint8_t node_id;
	uint8_t state;

	(void)can;
	if (er_proto_decode_node_heartbeat(frame, &node_id, &state)) {
		atomic_store(&gw->nodes[node_id].nmt_event, 0x100u | state);
	}
}

bool er_gateway_init(er_gateway_t *gw, const er_gateway_config_t *config)
{
	hal_can_filter_t filter;
	unsigned i;

	if (gw == NULL || config == NULL || config->can == NULL ||
	    config->publish == NULL || config->site_id == NULL ||
	    config->room_id == NULL || config->device_id == NULL) {
		return false;
	}
	memset(gw, 0, sizeof(*gw));
	gw->config = *config;
	if (gw->config.now_ms == NULL) {
		gw->config.now_ms = osal_now_ms;
	}
	if (gw->config.heartbeat_period_ms == 0) {
		gw->config.heartbeat_period_ms =
			ER_GATEWAY_DEFAULT_HEARTBEAT_PERIOD_MS;
	}
	if (gw->config.node_timeout_ms == 0) {
		gw->config.node_timeout_ms = ER_GATEWAY_DEFAULT_NODE_TIMEOUT_MS;
	}
	atomic_init(&gw->last_gm_ms, 0);
	atomic_init(&gw->gm_seen, false);
	for (i = 0; i <= ER_NODE_ID_MAX; i++) {
		atomic_init(&gw->nodes[i].packed, 0);
		atomic_init(&gw->nodes[i].last_seen_ms, 0);
		atomic_init(&gw->nodes[i].nmt_event, 0);
	}

	/* One consumer for all status ids: 0x180 .. 0x19f. */
	filter.extended = false;
	filter.id = ER_ID_NODE_STATUS_BASE;
	filter.mask = 0x7e0u;
	if (hq_can_subscribe(config->can, &filter, on_status_frame, gw,
			     &gw->status_consumer) != HQ_CAN_OK) {
		return false;
	}
	/* NMT error control: 0x701 .. 0x71f (boot-up and heartbeat). */
	filter.id = ER_ID_HEARTBEAT_BASE;
	filter.mask = 0x7e0u;
	if (hq_can_subscribe(config->can, &filter, on_node_heartbeat, gw,
			     &gw->nmt_consumer) != HQ_CAN_OK) {
		(void)hq_can_unsubscribe(config->can, gw->status_consumer);
		return false;
	}
	gw->boot_id = gw_now(gw);
	gw->initialized = true;
	return true;
}

void er_gateway_deinit(er_gateway_t *gw)
{
	if (gw == NULL || !gw->initialized) {
		return;
	}
	(void)hq_can_unsubscribe(gw->config.can, gw->nmt_consumer);
	(void)hq_can_unsubscribe(gw->config.can, gw->status_consumer);
	gw->initialized = false;
}

/* ---- MQTT side -------------------------------------------------------- */

static bool topic_for(const er_gateway_t *gw, unsigned node_id,
		      const char *leaf, char *out, size_t capacity)
{
	int n = snprintf(out, capacity,
			 "hq/v1/%s/%s/%s/puzzle/node%u/%s", gw->config.site_id,
			 gw->config.room_id, gw->config.device_id, node_id, leaf);

	return n > 0 && (size_t)n < capacity;
}

static bool publish_json(er_gateway_t *gw, unsigned node_id, const char *leaf,
			 const char *payload, bool retain)
{
	char topic[ER_GATEWAY_TOPIC_MAX];

	if (!topic_for(gw, node_id, leaf, topic, sizeof(topic))) {
		return false;
	}
	return gw->config.publish(topic, payload, 1, retain,
				  gw->config.publish_user);
}

static bool publish_state(er_gateway_t *gw, unsigned node_id,
			  const er_gateway_node_t *node, uint32_t now)
{
	char payload[ER_GATEWAY_PAYLOAD_MAX];
	const er_status_t *s = &node->status;

	(void)snprintf(payload, sizeof(payload),
		       "{\"v\":1,\"ts\":%" PRIu32 ",\"entity\":\"puzzle\","
		       "\"values\":{\"state\":\"%s\",\"attempts\":%u,"
		       "\"solved\":%s,\"solve_reason\":\"%s\","
		       "\"failsafe\":%s,\"online\":%s}}",
		       now, hq_puzzle_state_name((hq_puzzle_state_t)s->state),
		       (unsigned)s->attempts,
		       s->state == HQ_PUZZLE_STATE_SOLVED ? "true" : "false",
		       hq_puzzle_solve_reason_name(
			       (hq_puzzle_solve_reason_t)s->solve_reason),
		       (s->flags & ER_STATUS_FLAG_FAILSAFE) ? "true" : "false",
		       node->online ? "true" : "false");
	return publish_json(gw, node_id, "state", payload, true);
}

static bool publish_event(er_gateway_t *gw, unsigned node_id, const char *name,
			  uint32_t now)
{
	char payload[ER_GATEWAY_PAYLOAD_MAX];

	/* The sequence advances only when the event was accepted, so a retry
	 * carries the same seq and event_id. */
	(void)snprintf(payload, sizeof(payload),
		       "{\"v\":1,\"ts\":%" PRIu32 ",\"seq\":%" PRIu32 ","
		       "\"event_id\":\"%s-%" PRIx32 "-%" PRIu32 "\","
		       "\"entity\":\"puzzle\",\"name\":\"%s\"}",
		       now, gw->event_seq + 1u, gw->config.device_id,
		       gw->boot_id, gw->event_seq + 1u, name);
	if (!publish_json(gw, node_id, "event", payload, false)) {
		return false;
	}
	gw->event_seq++;
	return true;
}

static void send_heartbeat(er_gateway_t *gw, uint32_t now)
{
	hal_can_frame_t frame;

	er_proto_encode_heartbeat(&frame);
	if (hq_can_send(gw->config.can, &frame, ER_GATEWAY_TX_TIMEOUT_MS) ==
	    HQ_CAN_OK) {
		gw->last_heartbeat_ms = now;
		gw->heartbeat_sent = true;
	}
}

/* Start the nodes that announce boot-up or wait in pre-operational. A node
 * sends its heartbeat every 500 ms, so a lost command is repeated. */
static void start_waiting_nodes(er_gateway_t *gw)
{
	for (unsigned id = 1u; id <= ER_NODE_ID_MAX; id++) {
		unsigned event = atomic_exchange(&gw->nodes[id].nmt_event, 0u);
		unsigned state = event & 0xffu;

		if ((event & 0x100u) != 0u &&
		    (state == ER_NMT_BOOTUP || state == ER_NMT_PRE_OPERATIONAL)) {
			hal_can_frame_t frame;

			er_proto_encode_nmt(&frame, ER_NMT_CMD_START,
					    (uint8_t)id);
			(void)hq_can_send(gw->config.can, &frame,
					  ER_GATEWAY_TX_TIMEOUT_MS);
		}
	}
}

static bool game_master_present(const er_gateway_t *gw, uint32_t now)
{
	if (gw->config.gm_timeout_ms == 0) {
		return true;
	}
	return atomic_load(&gw->gm_seen) &&
	       elapsed_ms(now, atomic_load(&gw->last_gm_ms)) <
		       gw->config.gm_timeout_ms;
}

static void flush_events(er_gateway_t *gw, unsigned node_id,
			 er_gateway_node_t *node, uint32_t now)
{
	static const struct {
		uint8_t bit;
		const char *name;
	} events[] = { { ER_EVT_SOLVED, "solved" },
		       { ER_EVT_FAULT, "fault" },
		       { ER_EVT_ATTEMPT, "attempt" } };
	size_t i;

	for (i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
		if ((node->pending_events & events[i].bit) == 0u) {
			continue;
		}
		if (!publish_event(gw, node_id, events[i].name, now)) {
			return; /* retried on the next step */
		}
		node->pending_events &= (uint8_t)~events[i].bit;
	}
}

static void step_node(er_gateway_t *gw, unsigned node_id, uint32_t now)
{
	er_gateway_node_t *node = &gw->nodes[node_id];
	uint64_t word = atomic_load(&node->packed);
	er_status_t status;
	bool online;
	bool changed;

	if (word == 0) {
		return;
	}
	unpack_status(word, &status);
	online = elapsed_ms(now, atomic_load(&node->last_seen_ms)) <
		 gw->config.node_timeout_ms;

	changed = !node->published || online != node->online ||
		  status.state != node->status.state ||
		  status.solve_reason != node->status.solve_reason ||
		  status.attempts != node->status.attempts ||
		  status.flags != node->status.flags;
	if (changed) {
		er_status_t previous = node->status;
		bool had_previous = node->published;
		bool was_online = node->online;

		node->status = status;
		node->online = online;
		if (!publish_state(gw, node_id, node, now)) {
			/* Not delivered: keep the old view so the next step retries. */
			node->status = previous;
			node->published = had_previous;
			node->online = was_online;
			return;
		}
		node->published = true;
		if (!had_previous) {
			node->attempts_reported = status.attempts;
		} else {
			if (status.state == HQ_PUZZLE_STATE_SOLVED &&
			    previous.state != HQ_PUZZLE_STATE_SOLVED) {
				node->pending_events |= ER_EVT_SOLVED;
			}
			if (status.state == HQ_PUZZLE_STATE_FAULT &&
			    previous.state != HQ_PUZZLE_STATE_FAULT) {
				node->pending_events |= ER_EVT_FAULT;
			}
			if (status.attempts > node->attempts_reported) {
				node->pending_events |= ER_EVT_ATTEMPT;
			}
			node->attempts_reported = status.attempts;
		}
	}
	if (node->pending_events != 0u) {
		flush_events(gw, node_id, node, now);
	}
}

void er_gateway_step(er_gateway_t *gw)
{
	uint32_t now;
	unsigned id;

	if (gw == NULL || !gw->initialized) {
		return;
	}
	now = gw_now(gw);

	start_waiting_nodes(gw);

	if (game_master_present(gw, now) &&
	    (!gw->heartbeat_sent ||
	     (uint32_t)(now - gw->last_heartbeat_ms) >=
		     gw->config.heartbeat_period_ms)) {
		send_heartbeat(gw, now);
	}
	for (id = 1; id <= ER_NODE_ID_MAX; id++) {
		step_node(gw, id, now);
	}
}

/* ---- incoming MQTT ----------------------------------------------------- */

void er_gateway_command_filter(const er_gateway_t *gw, char *topic,
			       size_t capacity)
{
	(void)snprintf(topic, capacity, "hq/v1/%s/%s/%s/puzzle/+/cmd/+",
		       gw->config.site_id, gw->config.room_id,
		       gw->config.device_id);
}

void er_gateway_gm_heartbeat_filter(const er_gateway_t *gw, char *topic,
				    size_t capacity)
{
	(void)snprintf(topic, capacity, "hq/v1/%s/%s/gm/heartbeat",
		       gw->config.site_id, gw->config.room_id);
}

static bool command_from_name(const char *name, er_command_t *command)
{
	static const struct {
		const char *name;
		er_command_t command;
	} table[] = {
		{ "start", ER_CMD_START },
		{ "stop", ER_CMD_STOP },
		{ "reset", ER_CMD_RESET },
		{ "solve", ER_CMD_SOLVE },
	};
	size_t i;

	for (i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		if (strcmp(name, table[i].name) == 0) {
			*command = table[i].command;
			return true;
		}
	}
	return false;
}

bool er_gateway_on_mqtt_message(er_gateway_t *gw, const char *topic,
				const char *payload, size_t payload_len)
{
	char prefix[ER_GATEWAY_TOPIC_MAX];
	char gm[ER_GATEWAY_TOPIC_MAX];
	size_t prefix_len;
	unsigned node_id;
	er_command_t command;
	hal_can_frame_t frame;

	(void)payload;
	(void)payload_len;
	if (gw == NULL || !gw->initialized || topic == NULL) {
		return false;
	}

	er_gateway_gm_heartbeat_filter(gw, gm, sizeof(gm));
	if (strcmp(topic, gm) == 0) {
		atomic_store(&gw->last_gm_ms, gw_now(gw));
		atomic_store(&gw->gm_seen, true);
		return false;
	}

	(void)snprintf(prefix, sizeof(prefix), "hq/v1/%s/%s/%s/puzzle/node",
		       gw->config.site_id, gw->config.room_id,
		       gw->config.device_id);
	prefix_len = strlen(prefix);
	if (strncmp(topic, prefix, prefix_len) != 0) {
		return false;
	}
	/* "<id>/cmd/<name>": plain digits (no sign, space or leading zero). */
	{
		const char *p = topic + prefix_len;
		unsigned long id = 0;
		size_t n = 0;

		if (*p < '1' || *p > '9') {
			return false;
		}
		while (*p >= '0' && *p <= '9' && n < 3) {
			id = id * 10u + (unsigned long)(*p - '0');
			p++;
			n++;
		}
		if (id > ER_NODE_ID_MAX || strncmp(p, "/cmd/", 5) != 0) {
			return false;
		}
		p += 5;
		if (!command_from_name(p, &command)) {
			return false;
		}
		node_id = (unsigned)id;
	}

	er_proto_encode_command(&frame, (uint8_t)node_id, command);
	return hq_can_send(gw->config.can, &frame, ER_GATEWAY_TX_TIMEOUT_MS) ==
	       HQ_CAN_OK;
}
