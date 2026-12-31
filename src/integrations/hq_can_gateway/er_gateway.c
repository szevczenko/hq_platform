#include "er_gateway.h"
#include "er_gateway_child.h"
#include "er_gateway_command.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "osal_log.h"
#include "osal_task.h"

#define ER_GATEWAY_DEFAULT_HEARTBEAT_PERIOD_MS 200u
#define ER_GATEWAY_DEFAULT_NODE_TIMEOUT_MS 3000u
#define ER_GATEWAY_DEFAULT_SDO_TIMEOUT_MS 100u
#define ER_GATEWAY_SDO_MAX_RETRIES 2u
#define ER_GATEWAY_IDENT_BACKOFF_MIN_MS 1000u
#define ER_GATEWAY_IDENT_BACKOFF_MAX_MS 30000u
#define ER_GATEWAY_TX_TIMEOUT_MS 20u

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

/* Boot-up and heartbeat of a CAN node: remembered for step(), which starts
 * a node that waits in pre-operational (NMT start). */
static void on_node_heartbeat(hq_can_t *can, const hal_can_frame_t *frame,
			      void *user)
{
	er_gateway_t *gw = user;
	uint8_t node_id;
	uint8_t state;

	(void)can;
	if (er_proto_decode_node_heartbeat(frame, &node_id, &state)) {
		er_gateway_bus_node_t *bus = &gw->bus[node_id];

		/* The request is set first: a step that sees the node online
		 * also sees its boot-up. */
		if (state == ER_NMT_BOOTUP) {
			atomic_store(&bus->ident_requested, true);
		}
		atomic_store(&bus->last_heartbeat_ms, gw_now(gw));
		atomic_store(&bus->heartbeat_seen, true);
		atomic_store(&bus->nmt_event, 0x100u | state);
	}
}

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

bool er_gateway_init(er_gateway_t *gw, const er_gateway_config_t *config)
{
	hal_can_filter_t filter;
	unsigned i;

	if (gw == NULL || config == NULL || config->can == NULL ||
	    (config->device_count > 0u && config->devices == NULL)) {
		return false;
	}
	memset(gw, 0, sizeof(*gw));
	gw->config = *config;
	if (gw->config.now_ms == NULL) {
		gw->config.now_ms = osal_now_ms;
	}
	if (gw->config.heartbeat_period_ms == 0u) {
		gw->config.heartbeat_period_ms =
			ER_GATEWAY_DEFAULT_HEARTBEAT_PERIOD_MS;
	}
	if (gw->config.node_timeout_ms == 0u) {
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
	for (i = 0u; i <= ER_NODE_ID_MAX; i++) {
		atomic_init(&gw->bus[i].nmt_event, 0u);
		atomic_init(&gw->bus[i].ident_requested, false);
		atomic_init(&gw->bus[i].last_heartbeat_ms, 0u);
		atomic_init(&gw->bus[i].heartbeat_seen, false);
	}
	for (i = 0u; i < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; i++) {
		er_gateway_child_init_node(&gw->nodes[i]);
	}

	filter.extended = false;
	filter.id = ER_ID_HEARTBEAT_BASE;
	filter.mask = 0x7e0u;
	if (hq_can_subscribe(config->can, &filter, on_node_heartbeat, gw,
			     &gw->nmt_consumer) != HQ_CAN_OK) {
		return false;
	}
	if (CO_CANmodule_init(&gw->sdo_can_module, config->can, gw->sdo_rx,
			      CONFIG_HQ_CAN_GATEWAY_MAX_NODES, gw->sdo_tx,
			      CONFIG_HQ_CAN_GATEWAY_MAX_NODES, 0u) != CO_ERROR_NO) {
		(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
		return false;
	}
	/* No local object dictionary is needed for remote expedited uploads.
	 * The COB-IDs are set when a node takes the slot. */
	for (i = 0u; i < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; i++) {
		CO_SDOclient_t *client = &gw->sdo_client[i];

		CO_fifo_init(&client->bufFifo, client->buf, sizeof(client->buf));
		client->CANdevRx = &gw->sdo_can_module;
		client->CANdevRxIdx = (uint16_t)i;
		client->CANdevTx = &gw->sdo_can_module;
		client->CANdevTxIdx = (uint16_t)i;
	}
	CO_CANsetNormalMode(&gw->sdo_can_module);
	filter.id = 0u;
	filter.mask = 0u;
	if (hq_can_subscribe(config->can, &filter, er_gateway_child_on_frame,
			     gw, &gw->child_consumer) != HQ_CAN_OK) {
		CO_CANmodule_disable(&gw->sdo_can_module);
		(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
		return false;
	}
	gw->child_consumer_active = true;
	if (osal_mutex_create(&gw->command_mutex, "er_gw_cmd") != OSAL_SUCCESS ||
	    hq_integration_on_child_command(er_gateway_on_child_command, gw) !=
		    HQ_INTEGRATION_OK) {
		if (gw->command_mutex != NULL) {
			(void)osal_mutex_delete(gw->command_mutex);
		}
		(void)hq_can_unsubscribe(config->can, gw->child_consumer);
		gw->child_consumer_active = false;
		CO_CANmodule_disable(&gw->sdo_can_module);
		(void)hq_can_unsubscribe(config->can, gw->nmt_consumer);
		return false;
	}
	gw->child_command_registered = true;
	gw->initialized = true;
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
	return true;
}

void er_gateway_deinit(er_gateway_t *gw)
{
	unsigned int id;

	if (gw == NULL || !gw->initialized) {
		return;
	}
	if (gw->controller_heartbeat_registered) {
		(void)hq_integration_off_controller_heartbeat(on_controller_heartbeat, gw);
		gw->controller_heartbeat_registered = false;
	}
	if (gw->entity_handler_registered) {
		er_gateway_command_detach_entity(gw);
		gw->entity_handler_registered = false;
	}
	if (gw->child_command_registered) {
		(void)hq_integration_on_child_command(NULL, NULL);
		gw->child_command_registered = false;
	}
	for (id = 0u; id < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; id++) {
		er_gateway_child_reset(gw, &gw->nodes[id]);
	}
	if (gw->child_consumer_active) {
		(void)hq_can_unsubscribe(gw->config.can, gw->child_consumer);
		gw->child_consumer_active = false;
	}
	CO_CANmodule_disable(&gw->sdo_can_module);
	(void)hq_can_unsubscribe(gw->config.can, gw->nmt_consumer);
	/* The command handlers are unregistered: nobody else takes it. */
	(void)osal_mutex_delete(gw->command_mutex);
	gw->initialized = false;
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

er_gateway_node_t *er_gateway_find_node(er_gateway_t *gw, uint8_t node_id)
{
	if (gw == NULL || node_id > ER_NODE_ID_MAX ||
	    gw->node_slot[node_id] == 0u) {
		return NULL;
	}
	return &gw->nodes[gw->node_slot[node_id] - 1u];
}

/* The entry of @p node_id, taking a free slot on first use. NULL when the
 * table is full. */
static er_gateway_node_t *take_node(er_gateway_t *gw, uint8_t node_id)
{
	er_gateway_node_t *node = er_gateway_find_node(gw, node_id);
	unsigned int slot;

	if (node != NULL) {
		return node;
	}
	for (slot = 0u; slot < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; slot++) {
		if (gw->nodes[slot].node_id == 0u) {
			break;
		}
	}
	if (slot == CONFIG_HQ_CAN_GATEWAY_MAX_NODES) {
		return NULL;
	}
	node = &gw->nodes[slot];
	if (CO_SDOclient_setup(er_gateway_sdo_client(gw, node),
			       CO_CAN_ID_SDO_CLI + node_id,
			       CO_CAN_ID_SDO_SRV + node_id,
			       node_id) != CO_SDO_RT_ok_communicationEnd) {
		return NULL;
	}
	atomic_store(&node->node_id, node_id);
	gw->node_slot[node_id] = (uint8_t)(slot + 1u);
	return node;
}

static uint32_t node_bit(uint8_t node_id)
{
	return (uint32_t)1u << node_id;
}

static void reject_node(er_gateway_t *gw, uint8_t node_id)
{
	if ((gw->rejected_nodes & node_bit(node_id)) == 0u) {
		gw->rejected_nodes |= node_bit(node_id);
		osal_log_warning("[er-gateway] CAN node %u rejected: no slot",
				 (unsigned)node_id);
	}
}

static void release_node(er_gateway_t *gw, er_gateway_node_t *node)
{
	CO_SDOclientClose(er_gateway_sdo_client(gw, node));
	er_gateway_child_reset(gw, node);
	gw->node_slot[node->node_id] = 0u;
	atomic_store(&node->node_id, 0u);
	node->device_id[0] = '\0';
	node->ident_state = ER_GATEWAY_IDENT_IDLE;
	node->ident_backoff_ms = 0u;
}

void er_gateway_node_refused(er_gateway_t *gw, er_gateway_node_t *node)
{
	uint8_t node_id = node->node_id;

	release_node(gw, node);
	reject_node(gw, node_id);
	gw->refused_nodes |= node_bit(node_id);
	gw->refused_ms = gw_now(gw);
}

static bool node_online(const er_gateway_t *gw, uint8_t node_id, uint32_t now)
{
	const er_gateway_bus_node_t *bus = &gw->bus[node_id];

	return atomic_load(&bus->heartbeat_seen) &&
	       elapsed_ms(now, atomic_load(&bus->last_heartbeat_ms)) <
		       gw->config.node_timeout_ms;
}

static bool identification_start_read(er_gateway_t *gw, er_gateway_node_t *node)
{
	CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);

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
	CO_SDOclientClose(er_gateway_sdo_client(gw, node));
	node->ident_state = ER_GATEWAY_IDENT_FAILED;
	node->ident_failed_ms = gw_now(gw);
	if (node->ident_backoff_ms == 0u) {
		node->ident_backoff_ms = ER_GATEWAY_IDENT_BACKOFF_MIN_MS;
	} else if (node->ident_backoff_ms <
		   ER_GATEWAY_IDENT_BACKOFF_MAX_MS / 2u) {
		node->ident_backoff_ms *= 2u;
	} else {
		node->ident_backoff_ms = ER_GATEWAY_IDENT_BACKOFF_MAX_MS;
	}
	/* It holds a slot, so it is not rejected for the lack of one. */
	gw->rejected_nodes &= ~node_bit(node->node_id);
}

static void identification_retry(er_gateway_t *gw, er_gateway_node_t *node,
				 CO_SDO_abortCode_t abort_code)
{
	if (abort_code == CO_SDO_AB_TIMEOUT &&
	    node->ident_retries < ER_GATEWAY_SDO_MAX_RETRIES) {
		node->ident_retries++;
		if (identification_start_read(gw, node)) {
			return;
		}
	}
	identification_fail(gw, node);
}

static void identification_reset(er_gateway_t *gw, er_gateway_node_t *node)
{
	er_gateway_child_reset(gw, node);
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

/* A full table gives up the slot of a silent node to a waiting one. */
static er_gateway_node_t *replace_offline_node(er_gateway_t *gw,
					       uint8_t node_id, uint32_t now)
{
	unsigned int slot;

	for (slot = 0u; slot < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; slot++) {
		er_gateway_node_t *node = &gw->nodes[slot];
		uint8_t old_id = node->node_id;

		if (old_id != 0u && !node_online(gw, old_id, now)) {
			release_node(gw, node);
			reject_node(gw, old_id);
			return take_node(gw, node_id);
		}
	}
	return NULL;
}

/* Give a slot to the rejected nodes that are on the bus. */
static void admit_rejected_nodes(er_gateway_t *gw, uint32_t now)
{
	bool retry_refused =
		elapsed_ms(now, gw->refused_ms) >= ER_GATEWAY_REFUSED_RETRY_MS;
	uint8_t id;

	if (gw->rejected_nodes == 0u) {
		return;
	}
	for (id = 1u; id <= ER_NODE_ID_MAX; id++) {
		er_gateway_node_t *node;

		if ((gw->rejected_nodes & node_bit(id)) == 0u ||
		    er_gateway_find_node(gw, id) != NULL ||
		    !node_online(gw, id, now) ||
		    ((gw->refused_nodes & node_bit(id)) != 0u &&
		     !retry_refused)) {
			continue;
		}
		node = take_node(gw, id);
		if (node == NULL) {
			node = replace_offline_node(gw, id, now);
		}
		if (node != NULL) {
			gw->refused_nodes &= ~node_bit(id);
			identification_reset(gw, node);
		}
	}
}

/*
 * A boot-up starts the identification of a node, and so does any heartbeat of
 * a node that has no slot yet. A rejected node is left to
 * admit_rejected_nodes().
 */
static void start_identification(er_gateway_t *gw, uint32_t now)
{
	uint8_t id;

	for (id = 1u; id <= ER_NODE_ID_MAX; id++) {
		/* Read before the request: see on_node_heartbeat(). */
		bool online = node_online(gw, id, now);
		bool bootup =
			atomic_exchange(&gw->bus[id].ident_requested, false);
		er_gateway_node_t *node;

		if (!bootup &&
		    (!online || er_gateway_find_node(gw, id) != NULL ||
		     (gw->rejected_nodes & node_bit(id)) != 0u)) {
			continue;
		}
		node = take_node(gw, id);
		if (node == NULL) {
			reject_node(gw, id);
			continue;
		}
		gw->refused_nodes &= ~node_bit(id);
		node->ident_backoff_ms = 0u;
		identification_reset(gw, node);
	}
}

/* A failed identification of a node that is still heard is tried again. */
static bool identification_retry_due(const er_gateway_t *gw,
				     const er_gateway_node_t *node,
				     uint32_t now)
{
	return node->ident_state == ER_GATEWAY_IDENT_FAILED &&
	       elapsed_ms(now, node->ident_failed_ms) >=
		       node->ident_backoff_ms &&
	       node_online(gw, node->node_id, now);
}

static void identification_step(er_gateway_t *gw, uint32_t now,
				uint32_t elapsed_us)
{
	unsigned slot;

	start_identification(gw, now);
	admit_rejected_nodes(gw, now);
	for (slot = 0u; slot < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; slot++) {
		er_gateway_node_t *node = &gw->nodes[slot];
		CO_SDOclient_t *client = er_gateway_sdo_client(gw, node);
		CO_SDO_abortCode_t abort_code = CO_SDO_AB_NONE;
		CO_SDO_return_t result;
		uint8_t data[4];
		uint32_t value;
		bool started = false;

		if (identification_retry_due(gw, node, now)) {
			identification_reset(gw, node);
		}
		if (node->ident_state == ER_GATEWAY_IDENT_READY) {
			er_gateway_child_identified(gw, node);
		}
		if (node->ident_state == ER_GATEWAY_IDENT_QUEUED) {
			if (!identification_start_read(gw, node)) {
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
			identification_retry(gw, node, abort_code);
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
			node->ident_backoff_ms = 0u;
			continue;
		}

		node->ident_subindex++;
		node->ident_retries = 0u;
		if (!identification_start_read(gw, node)) {
			identification_fail(gw, node);
		}
	}
}

/* Start the nodes that announce boot-up or wait in pre-operational. A node
 * sends its heartbeat every 500 ms, so a lost command is repeated. */
static void start_waiting_nodes(er_gateway_t *gw)
{
	for (unsigned id = 1u; id <= ER_NODE_ID_MAX; id++) {
		unsigned event = atomic_exchange(&gw->bus[id].nmt_event, 0u);
		unsigned state = event & 0xffu;

		if ((event & 0x100u) != 0u &&
		    (state == ER_NMT_BOOTUP || state == ER_NMT_PRE_OPERATIONAL)) {
			hal_can_frame_t frame;

			er_proto_encode_nmt(&frame, ER_NMT_CMD_START,
					    (uint8_t)id);
			(void)hq_can_send(gw->config.can, &frame,
					  ER_GATEWAY_TX_TIMEOUT_MS);
		}
		if ((event & 0x100u) != 0u && state == ER_NMT_OPERATIONAL) {
			er_gateway_node_t *node =
				er_gateway_find_node(gw, (uint8_t)id);

			if (node != NULL && node->game_wait_operational) {
				atomic_store(&node->game_retry_now, true);
			}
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
	identification_step(gw, now, elapsed_us);

	if (game_master_present(gw, now) &&
	    (!gw->heartbeat_sent ||
	     (uint32_t)(now - gw->last_heartbeat_ms) >=
		     gw->config.heartbeat_period_ms)) {
		send_heartbeat(gw, now);
	}
	for (id = 0u; id < CONFIG_HQ_CAN_GATEWAY_MAX_NODES; id++) {
		if (gw->nodes[id].node_id != 0u) {
			er_gateway_child_step(gw, &gw->nodes[id], now,
					      elapsed_us);
		}
	}
}

bool er_gateway_add_state(const er_gateway_t *gw, struct cJSON *state)
{
	cJSON *rejected;
	unsigned int oversize = 0u;
	uint8_t id;

	if (gw == NULL || state == NULL) {
		return false;
	}
	rejected = cJSON_AddArrayToObject(state, "rejected_nodes");
	if (rejected == NULL) {
		return false;
	}
	for (id = 1u; id <= ER_NODE_ID_MAX; id++) {
		if ((gw->oversize_state_nodes & node_bit(id)) != 0u) {
			oversize++;
		}
		if ((gw->rejected_nodes & node_bit(id)) != 0u) {
			cJSON *item = cJSON_CreateNumber(id);

			if (item == NULL ||
			    !cJSON_AddItemToArray(rejected, item)) {
				cJSON_Delete(item);
				return false;
			}
		}
	}
	return cJSON_AddNumberToObject(state, "oversize_state_nodes",
				       oversize) != NULL;
}
