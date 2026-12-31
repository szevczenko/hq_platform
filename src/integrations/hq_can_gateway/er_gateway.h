/**
 * @file er_gateway.h
 * @brief CANopen node discovery and entity child-device gateway.
 *
 * Generated contract tables define every TPDO, event, command and parameter.
 * Events are read from the FIFO of a node, record by record, over the same SDO
 * client that serves commands, and acknowledged after publication.
 * The gateway identifies nodes, starts them with NMT, publishes them through
 * hq_integration child-device calls and forwards the game-controller heartbeat.
 *
 * Threading: CAN callbacks only queue frames and update atomic heartbeat and
 * discovery state. er_gateway_step() belongs to one task. Integration command
 * and heartbeat callbacks may run on the integration task. Heartbeats use
 * atomics; commands go into the bounded per-node queues under command_mutex,
 * which both tasks hold only for short sections without I/O or callbacks.
 */

#ifndef ER_GATEWAY_H
#define ER_GATEWAY_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "CANopen.h"
#include "er_proto.h"
#include "hq_can.h"
#include "hq_can_gateway.h"
#include "hq_config.h"
#include "hq_entity.h"
#include "hq_integration.h"
#include "osal_mutex.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ER_GATEWAY_DEVICE_ID_MAX (HQ_INTEGRATION_ID_MAX_LEN + 1u)
#define ER_GATEWAY_CHILD_QUEUE_SIZE 8u
#define ER_GATEWAY_CHILD_TPDOS_MAX HQ_INTEGRATION_ENTITIES_MAX
#define ER_GATEWAY_CHILD_EVENT_JSON_MAX 1024u
/** Pause before a child refused by the integration is tried again. */
#define ER_GATEWAY_REFUSED_RETRY_MS 5000u

struct cJSON;

#ifndef CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE
#define CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE 4
#endif
#ifndef CONFIG_HQ_CAN_GATEWAY_MAX_NODES
#define CONFIG_HQ_CAN_GATEWAY_MAX_NODES 8
#endif
#ifndef CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX
#define CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX 1024
#endif

typedef char er_gateway_max_nodes_fits_integration
	[CONFIG_HQ_CAN_GATEWAY_MAX_NODES <= HQ_INTEGRATION_CHILDREN_MAX ? 1 : -1];
typedef char er_gateway_node_ids_fit_masks[ER_NODE_ID_MAX < 32u ? 1 : -1];
typedef char er_gateway_child_state_fits_integration
	[CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX <= HQ_INTEGRATION_STATE_MAX_BYTES ?
		 1 : -1];

typedef enum er_gateway_ident_state {
	ER_GATEWAY_IDENT_IDLE = 0,
	ER_GATEWAY_IDENT_QUEUED,
	ER_GATEWAY_IDENT_READING,
	ER_GATEWAY_IDENT_READY,
	ER_GATEWAY_IDENT_FAILED
} er_gateway_ident_state_t;

typedef struct er_gateway_config {
	hq_can_t *can; /**< Started instance. */
	/** Prefix for "<prefix>-<serial hex>" node ids; NULL: "node". */
	const char *node_device_prefix;
	uint32_t heartbeat_period_ms; /**< CAN heartbeat; 0: 200 */
	uint16_t sdo_timeout_ms; /**< Per response timeout; 0: 100 */
	/**
	 * 0: the gateway is the game master and always sends the CAN heartbeat.
	 * Otherwise the heartbeat is forwarded only while the controller heartbeat
	 * from hq_integration_on_controller_heartbeat() is younger than this many
	 * milliseconds.
	 */
	uint32_t gm_timeout_ms;
	uint32_t node_timeout_ms; /**< Heartbeat timeout; 0: 3000 */
	/** Optional; default OSAL. Called from CAN and integration tasks as well as
	 *  the stepping task, so it must be thread-safe. */
	uint32_t (*now_ms)(void *context);
	void *now_ms_context;
	/** Generated device contracts used to decode and describe children. */
	const hq_can_gateway_device_t *devices;
	size_t device_count;
	/** Optional entity runtime for the gateway's own device-level commands.
	 * Must stay initialized until er_gateway_deinit(). */
	hq_entity_t *entity_device;
	/** Firmware version reported in each child's meta document. */
	const char *fw_version;
} er_gateway_config_t;

typedef struct er_gateway_child_tpdo_state {
	bool valid;
	uint8_t length;
	uint8_t data[HAL_CAN_MAX_DATA_LEN];
} er_gateway_child_tpdo_state_t;

/** Reading of one record of the event FIFO of a node. */
typedef enum er_gateway_fifo_step {
	ER_GATEWAY_FIFO_IDLE = 0,
	ER_GATEWAY_FIFO_BOOT_ID,
	ER_GATEWAY_FIFO_SEQ,
	ER_GATEWAY_FIFO_ENTITY,
	ER_GATEWAY_FIFO_CODE,
	ER_GATEWAY_FIFO_LENGTH,
	ER_GATEWAY_FIFO_DATA,
	ER_GATEWAY_FIFO_PUBLISH, /**< No transfer: the record is in RAM */
	ER_GATEWAY_FIFO_ACK,
	ER_GATEWAY_FIFO_LOST /**< After the last record */
} er_gateway_fifo_step_t;

typedef struct er_gateway_event_fifo {
	uint8_t step; /**< er_gateway_fifo_step_t */
	bool sdo_active;
	bool pending; /**< Records may be left on the node */
	bool retry_wait;
	uint8_t entity;
	uint8_t code;
	uint8_t length;
	uint8_t data[HQ_CAN_GATEWAY_EVENT_DATA_SIZE];
	uint32_t retry_ms;
	uint32_t newest;  /**< Seq of the newest event, from the TPDO */
	uint32_t probed;  /**< @c newest when the last seq read started */
	uint32_t drained; /**< Value of @c newest that a drain has covered */
	uint32_t seq;     /**< Of the record being read */
	uint32_t published; /**< Seq of the last published record; 0: none */
	uint32_t boot_id; /**< Of the node */
} er_gateway_event_fifo_t;

typedef struct er_gateway_command_slot {
	const hq_can_gateway_command_t *command;
	const hq_can_gateway_parameter_t *parameter;
	void *defer_token;
	char *payload_json;
	void *json;
	size_t next_param;
	bool transfer_active;
	bool transfer_final;
	const uint8_t *transfer_data;
	size_t transfer_size;
	size_t transfer_written;
	uint8_t scalar_data[4];
} er_gateway_command_slot_t;

/** What the CAN receive task has heard from one node id. Kept for every id,
 *  unlike the node table. */
typedef struct er_gateway_bus_node {
	atomic_uint nmt_event; /* 0x100 | NMT state of the last heartbeat; 0: handled */
	atomic_bool ident_requested;
	atomic_uint last_heartbeat_ms;
	atomic_bool heartbeat_seen;
} er_gateway_bus_node_t;

typedef struct er_gateway_node {
	/** 0: free slot. Written by the step task, read by the CAN callback. */
	atomic_uchar node_id;
	uint32_t vendor_id;
	uint32_t product_code;
	uint32_t revision;
	uint32_t serial;
	char device_id[ER_GATEWAY_DEVICE_ID_MAX];
	atomic_int ident_state; /**< er_gateway_ident_state_t */
	uint8_t ident_subindex;
	uint8_t ident_retries;
	uint32_t ident_backoff_ms; /**< Pause after a failure; 0: none yet */
	uint32_t ident_failed_ms;  /**< Time of the last failure */
	atomic_uintptr_t child_device;
	atomic_bool child_ready;
	atomic_bool child_command_ready;
	atomic_uint child_frame_head;
	atomic_uint child_frame_tail;
	hal_can_frame_t child_frames[ER_GATEWAY_CHILD_QUEUE_SIZE];
	/** Counts the resets of the slot; a queued frame carries the value it
	 *  was accepted under and is dropped once that is outdated. */
	atomic_uint child_frame_generation;
	uint8_t child_frame_generations[ER_GATEWAY_CHILD_QUEUE_SIZE];
	er_gateway_child_tpdo_state_t child_tpdos[ER_GATEWAY_CHILD_TPDOS_MAX];
	hq_integration_child_t child;
	char contract_rev[9];
	bool child_added;
	/** Known product, other revision. Written by the step task before
	 *  child_command_ready, read under command_mutex. */
	bool child_revision_mismatch;
	bool child_online;
	bool child_online_valid;
	bool child_state_dirty;
	bool child_state_published;
	/** Events the node dropped because its FIFO was full. */
	uint16_t child_events_lost;
	char child_last_state[CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX + 1u];
	size_t child_initial_tpdo_index;
	size_t child_initial_field_index;
	bool child_initial_sdo_active;
	bool child_initial_sdo_done;
	er_gateway_event_fifo_t child_fifo;
	atomic_uint child_command_head;
	atomic_uint child_command_tail;
	er_gateway_command_slot_t child_commands[CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE];
	bool child_command_active;
	/** The node has not acknowledged the current game state. */
	atomic_bool game_command_pending;
	/** Write it at once, whatever a back-off says. */
	atomic_bool game_retry_now;
	/* The write of the game state; er_gateway_step() only. */
	bool game_sdo_active;
	bool game_sdo_value;
	bool game_sync_failed; /**< In the child state until a write succeeds */
	bool game_wait_operational;
	bool game_retry_wait;
	uint16_t game_backoff_ms;
	uint32_t game_retry_ms;
	bool child_silent; /**< Heartbeat timed out since it was last heard */
} er_gateway_node_t;

typedef struct er_gateway {
	er_gateway_config_t config;
	er_gateway_bus_node_t bus[ER_NODE_ID_MAX + 1u]; /* indexed by node id */
	/** Node table; a slot is taken at the first heartbeat of a node. */
	er_gateway_node_t nodes[CONFIG_HQ_CAN_GATEWAY_MAX_NODES];
	uint8_t node_slot[ER_NODE_ID_MAX + 1u]; /* slot + 1; 0: none */
	/* Sets of node ids, bit n for node n; er_gateway_step() only. */
	uint32_t rejected_nodes; /**< Without a slot, or refused and retried */
	uint32_t refused_nodes; /**< Rejected: child refused, waits for retry */
	uint32_t oversize_state_nodes; /**< A state document was too large */
	uint32_t refused_ms; /**< Time of the last refusal */
	/** Scratch for child state documents; used by er_gateway_step() only. */
	char state_document[CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX + 1u];
	hq_can_consumer_t nmt_consumer;
	hq_can_consumer_t child_consumer;
	bool child_consumer_active;
	osal_mutex_id_t command_mutex; /**< Guards the command queues */
	bool child_command_registered;
	bool controller_heartbeat_registered;
	bool entity_handler_registered;
	bool game_active;
	bool game_active_valid;
	CO_CANmodule_t sdo_can_module;
	CO_CANrx_t sdo_rx[CONFIG_HQ_CAN_GATEWAY_MAX_NODES];
	CO_CANtx_t sdo_tx[CONFIG_HQ_CAN_GATEWAY_MAX_NODES];
	CO_SDOclient_t sdo_client[CONFIG_HQ_CAN_GATEWAY_MAX_NODES]; /* by slot */
	uint32_t last_sdo_step_ms;
	bool sdo_stepped;
	uint32_t last_heartbeat_ms;
	bool heartbeat_sent;
	atomic_uint last_gm_ms;
	atomic_bool gm_seen;
	bool initialized;
} er_gateway_t;

bool er_gateway_init(er_gateway_t *gw, const er_gateway_config_t *config);
void er_gateway_deinit(er_gateway_t *gw);

/** Heartbeat, node identification, supervision and publication of changes. */
void er_gateway_step(er_gateway_t *gw);

/**
 * Add the gateway's own members to its state document: `rejected_nodes`, the
 * ids of the CAN nodes that have no slot, and `oversize_state_nodes`, the
 * number of nodes that had a state document over
 * CONFIG_HQ_CAN_GATEWAY_CHILD_STATE_MAX dropped since the start. Call from the
 * task of er_gateway_step().
 */
bool er_gateway_add_state(const er_gateway_t *gw, struct cJSON *state);

/** Table entry of @p node_id, or NULL when it holds no slot. */
er_gateway_node_t *er_gateway_find_node(er_gateway_t *gw, uint8_t node_id);

/** SDO client of the slot that holds @p node. */
static inline CO_SDOclient_t *
er_gateway_sdo_client(er_gateway_t *gw, const er_gateway_node_t *node)
{
	return &gw->sdo_client[node - gw->nodes];
}

#ifdef __cplusplus
}
#endif

#endif /* ER_GATEWAY_H */
