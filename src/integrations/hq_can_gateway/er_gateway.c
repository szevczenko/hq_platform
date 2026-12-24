#include "er_gateway.h"
#include "er_gateway_child.h"
#include "er_gateway_command.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "hq_puzzle.h"
#include "osal_task.h"

#define ER_GATEWAY_DEFAULT_HEARTBEAT_PERIOD_MS 200u
#define ER_GATEWAY_DEFAULT_NODE_TIMEOUT_MS 3000u
#define ER_GATEWAY_DEFAULT_SDO_TIMEOUT_MS 100u
#define ER_GATEWAY_SDO_MAX_RETRIES 2u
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
#if ER_GATEWAY_WITH_CHILDREN
		atomic_store(&gw->nodes[node_id].last_heartbeat_ms, gw_now(gw));
		atomic_store(&gw->nodes[node_id].heartbeat_seen, true);
#endif
		if (state == ER_NMT_BOOTUP) {
			atomic_store(&gw->nodes[node_id].ident_requested, true);
		}
		atomic_store(&gw->nodes[node_id].nmt_event, 0x100u | state);
	}
}

#if ER_GATEWAY_WITH_CHILDREN
static void on_controller_heartbeat(uint64_t ts_ms, uint32_t seq, void *user)
{
	er_gateway_t *gw = user;

	(void)ts_ms;
	(void)seq;
	if (gw == NULL || !gw->initialized) {
		return;
	}
	atomic_store(&gw->last_gm_ms, gw_now(gw));
	atomic_store(&gw->gm_seen, true);
}
#endif

bool er_gateway_init(er_gateway_t *gw, const er_gateway_config_t *config)
{
	hal_can_filter_t filter;
	unsigned i;

	if (gw == NULL || config == NULL || config->can == NULL ||
	    config->site_id == NULL || config->room_id == NULL ||
	    config->device_id == NULL ||
	    (config->device_count > 0u && config->devices == NULL)) {
		return false;
	}
#if !ER_GATEWAY_WITH_CHILDREN
	if (config->use_child_devices || config->publish == NULL) {
		return false;
	}
#endif
	memset(gw, 0, sizeof(*gw));
#if ER_GATEWAY_WITH_CHILDREN
	atomic_flag_clear(&gw->child_command_lock);
#endif
	gw->config = *config;
	if (gw->config.publish == NULL) {
		gw->config.use_child_devices = true;
	}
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
	if (gw->config.node_device_prefix == NULL) {
		gw->config.node_device_prefix = "node";
	}
	if (gw->config.node_device_prefix[0] == '\0') {
		return false;
	}
	if (gw->config.sdo_timeout_ms == 0u) {
		gw->config.sdo_timeout_ms = ER_GATEWAY_DEFAULT_SDO_TIMEOUT_MS;
	}
	atomic_init(&gw->last_gm_ms, 0);
	atomic_init(&gw->gm_seen, false);
	for (i = 0; i <= ER_NODE_ID_MAX; i++) {
		atomic_init(&gw->nodes[i].packed, 0);
		atomic_init(&gw->nodes[i].last_seen_ms, 0);
		atomic_init(&gw->nodes[i].nmt_event, 0);
		atomic_init(&gw->nodes[i].ident_requested, false);
		gw->nodes[i].node_id = (uint8_t)i;
		er_gateway_child_init_node(&gw->nodes[i]);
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
	if (CO_CANmodule_init(&gw->sdo_can_module, config->can, gw->sdo_rx,
			      ER_NODE_ID_MAX + 1u, gw->sdo_tx,
			      ER_NODE_ID_MAX + 1u, 0u) != CO_ERROR_NO) {
		(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
		(void)hq_can_unsubscribe(config->can, gw->status_consumer);
		return false;
	}
	/* No local object dictionary is needed for remote expedited uploads. */
	for (i = 1u; i <= ER_NODE_ID_MAX; i++) {
		CO_SDOclient_t *client = &gw->sdo_client[i];

		CO_fifo_init(&client->bufFifo, client->buf, sizeof(client->buf));
		client->CANdevRx = &gw->sdo_can_module;
		client->CANdevRxIdx = (uint16_t)i;
		client->CANdevTx = &gw->sdo_can_module;
		client->CANdevTxIdx = (uint16_t)i;
		if (CO_SDOclient_setup(client, CO_CAN_ID_SDO_CLI + i,
				       CO_CAN_ID_SDO_SRV + i, (uint8_t)i) !=
		    CO_SDO_RT_ok_communicationEnd) {
			CO_CANmodule_disable(&gw->sdo_can_module);
			(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
			(void)hq_can_unsubscribe(config->can, gw->status_consumer);
			return false;
		}
	}
	CO_CANsetNormalMode(&gw->sdo_can_module);
#if ER_GATEWAY_WITH_CHILDREN
	if (gw->config.use_child_devices) {
		filter.id = 0u;
		filter.mask = 0u;
		if (hq_can_subscribe(config->can, &filter, er_gateway_child_on_frame,
				     gw, &gw->child_consumer) != HQ_CAN_OK) {
			CO_CANmodule_disable(&gw->sdo_can_module);
			(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
			(void)hq_can_unsubscribe(config->can, gw->status_consumer);
			return false;
		}
		gw->child_consumer_active = true;
		if (hq_integration_on_child_command(er_gateway_on_child_command, gw) !=
		    HQ_INTEGRATION_OK) {
			(void)hq_can_unsubscribe(config->can, gw->child_consumer);
			gw->child_consumer_active = false;
			CO_CANmodule_disable(&gw->sdo_can_module);
			(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
			(void)hq_can_unsubscribe(config->can, gw->status_consumer);
			return false;
		}
		gw->child_command_registered = true;
	}
#endif
	gw->boot_id = gw_now(gw);
	gw->initialized = true;
#if ER_GATEWAY_WITH_CHILDREN
	if (gw->config.gm_timeout_ms != 0u) {
		if (hq_integration_on_controller_heartbeat(on_controller_heartbeat, gw) !=
		    HQ_INTEGRATION_OK) {
			er_gateway_deinit(gw);
			return false;
		}
		gw->controller_heartbeat_registered = true;
	}
	if (er_gateway_command_attach_entity(gw) != HQ_ENTITY_OK) {
		er_gateway_deinit(gw);
		return false;
	}
	gw->entity_handler_registered = gw->config.entity_device != NULL;
#endif
	return true;
}

void er_gateway_deinit(er_gateway_t *gw)
{
	if (gw == NULL || !gw->initialized) {
		return;
	}
#if ER_GATEWAY_WITH_CHILDREN
	if (gw->controller_heartbeat_registered) {
		(void)hq_integration_off_controller_heartbeat(on_controller_heartbeat, gw);
		gw->controller_heartbeat_registered = false;
	}
	if (gw->entity_handler_registered) {
		er_gateway_command_detach_entity(gw);
		gw->entity_handler_registered = false;
	}
	{
		unsigned int id;

		if (gw->config.use_child_devices && gw->child_command_registered) {
			(void)hq_integration_on_child_command(NULL, NULL);
			gw->child_command_registered = false;
		}
		for (id = 1u; id <= ER_NODE_ID_MAX; id++) {
			er_gateway_child_reset(gw, &gw->nodes[id]);
		}
	}
	if (gw->config.use_child_devices && gw->child_consumer_active) {
		(void)hq_can_unsubscribe(gw->config.can, gw->child_consumer);
		gw->child_consumer_active = false;
	}
#endif
	CO_CANmodule_disable(&gw->sdo_can_module);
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

/* ---- node identification ------------------------------------------------ */

static bool identification_start_read(er_gateway_t *gw, uint8_t node_id)
{
	er_gateway_node_t *node = &gw->nodes[node_id];
	CO_SDOclient_t *client = &gw->sdo_client[node_id];

	CO_SDOclientClose(client);
	if (CO_SDOclientUploadInitiate(client, 0x1018u, node->ident_subindex,
				       gw->config.sdo_timeout_ms, false) !=
	    CO_SDO_RT_ok_communicationEnd) {
		return false;
	}
	node->ident_state = ER_GATEWAY_IDENT_READING;
	return true;
}

static void identification_fail(er_gateway_t *gw, er_gateway_node_t *node)
{
	CO_SDOclientClose(&gw->sdo_client[node->node_id]);
	node->ident_state = ER_GATEWAY_IDENT_FAILED;
}

static void identification_retry(er_gateway_t *gw, uint8_t node_id,
				 CO_SDO_abortCode_t abort_code)
{
	er_gateway_node_t *node = &gw->nodes[node_id];

	if (abort_code == CO_SDO_AB_TIMEOUT &&
	    node->ident_retries < ER_GATEWAY_SDO_MAX_RETRIES) {
		node->ident_retries++;
		if (identification_start_read(gw, node_id)) {
			return;
		}
	}
	identification_fail(gw, node);
}

static void identification_reset(er_gateway_t *gw, er_gateway_node_t *node,
				 uint8_t node_id)
{
	er_gateway_child_reset(gw, node);
	node->node_id = node_id;
	node->vendor_id = 0u;
	node->product_code = 0u;
	node->revision = 0u;
	node->serial = 0u;
	node->device_id[0] = '\0';
	node->ident_state = ER_GATEWAY_IDENT_QUEUED;
	node->ident_subindex = 1u;
	node->ident_retries = 0u;
}

static void identification_store(er_gateway_node_t *node, uint32_t value)
{
	switch (node->ident_subindex) {
	case 1u:
		node->vendor_id = value;
		break;
	case 2u:
		node->product_code = value;
		break;
	case 3u:
		node->revision = value;
		break;
	case 4u:
		node->serial = value;
		break;
	default:
		break;
	}
}

static void identification_step(er_gateway_t *gw, uint32_t elapsed_us)
{
	unsigned id;

	for (id = 1u; id <= ER_NODE_ID_MAX; id++) {
		er_gateway_node_t *node = &gw->nodes[id];
		CO_SDOclient_t *client = &gw->sdo_client[id];
		CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
		CO_SDO_return_t result;
		uint8_t data[4];
		uint32_t value;
		bool started = false;

		if (atomic_exchange(&node->ident_requested, false)) {
			identification_reset(gw, node, (uint8_t)id);
		}
#if ER_GATEWAY_WITH_CHILDREN
		if (gw->config.use_child_devices &&
		    node->ident_state == ER_GATEWAY_IDENT_READY) {
			er_gateway_child_identified(gw, node);
		}
#endif
		if (node->ident_state == ER_GATEWAY_IDENT_QUEUED) {
			if (!identification_start_read(gw, (uint8_t)id)) {
				identification_fail(gw, node);
				continue;
			}
			started = true;
		} else if (node->ident_state != ER_GATEWAY_IDENT_READING) {
			continue;
		}

		result = CO_SDOclientUpload(client, started ? 0u : elapsed_us,
					    false, &abort_code, NULL, NULL, NULL);
		if (result > 0) {
			continue;
		}
		if (result < 0) {
			identification_retry(gw, (uint8_t)id, abort_code);
			continue;
		}
		if (CO_SDOclientUploadBufRead(client, data, sizeof(data)) !=
		    sizeof(data)) {
			identification_fail(gw, node);
			continue;
		}
		value = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
			((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
		identification_store(node, value);
		CO_SDOclientClose(client);

		if (node->ident_subindex == 4u) {
			int written = snprintf(node->device_id, sizeof(node->device_id),
					       "%s-%08" PRIx32,
					       gw->config.node_device_prefix, node->serial);

			if (written < 0 || (size_t)written >= sizeof(node->device_id)) {
				identification_fail(gw, node);
				continue;
			}
			node->ident_state = ER_GATEWAY_IDENT_READY;
			continue;
		}

		node->ident_subindex++;
		node->ident_retries = 0u;
		if (!identification_start_read(gw, (uint8_t)id)) {
			identification_fail(gw, node);
		}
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
	uint32_t elapsed_us;
	unsigned id;

	if (gw == NULL || !gw->initialized) {
		return;
	}
	now = gw_now(gw);
	elapsed_us = gw->sdo_stepped ?
			     elapsed_ms(now, gw->last_sdo_step_ms) * 1000u :
			     0u;
	gw->last_sdo_step_ms = now;
	gw->sdo_stepped = true;

	start_waiting_nodes(gw);
	CO_CANmodule_process(&gw->sdo_can_module);
	identification_step(gw, elapsed_us);

	if (game_master_present(gw, now) &&
	    (!gw->heartbeat_sent ||
	     (uint32_t)(now - gw->last_heartbeat_ms) >=
		     gw->config.heartbeat_period_ms)) {
		send_heartbeat(gw, now);
	}
	for (id = 1; id <= ER_NODE_ID_MAX; id++) {
#if ER_GATEWAY_WITH_CHILDREN
		if (gw->config.use_child_devices) {
			er_gateway_child_step(gw, &gw->nodes[id], now, elapsed_us);
			continue;
		}
		(void)er_gateway_command_step(gw, &gw->nodes[id], elapsed_us);
#endif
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
#if !ER_GATEWAY_WITH_CHILDREN
	char gm[ER_GATEWAY_TOPIC_MAX];
#endif
	size_t prefix_len;
	unsigned node_id;
	er_command_t command;
	hal_can_frame_t frame;

	(void)payload;
	(void)payload_len;
	if (gw == NULL || !gw->initialized || topic == NULL) {
		return false;
	}

#if !ER_GATEWAY_WITH_CHILDREN
	er_gateway_gm_heartbeat_filter(gw, gm, sizeof(gm));
	if (strcmp(topic, gm) == 0) {
		atomic_store(&gw->last_gm_ms, gw_now(gw));
		atomic_store(&gw->gm_seen, true);
		return false;
	}
#endif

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
