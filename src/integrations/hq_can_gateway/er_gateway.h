/**
 * @file er_gateway.h
 * @brief Escape-room gateway: tracks CAN puzzle nodes, sends the game-master
 *        heartbeat and bridges node state and commands to MQTT.
 *
 * The bridge is transport-neutral: the owner supplies a publish function and
 * passes received MQTT messages to er_gateway_on_mqtt_message(), so the same
 * code runs against hq_mqtt (escape_room_gateway) and against a recording
 * stub (the host test). Topics follow contracts/mqtt.asyncapi.yaml:
 *
 *   publish  hq/v1/<site>/<room>/<device>/puzzle/node<N>/state  (retained)
 *   publish  hq/v1/<site>/<room>/<device>/puzzle/node<N>/event
 *   receive  hq/v1/<site>/<room>/<device>/puzzle/node<N>/cmd/<name>
 *   receive  hq/v1/<site>/<room>/gm/heartbeat (legacy builds only)
 *
 * Threading: CAN callbacks only store node status and boot-up requests in
 * atomics. er_gateway_step() belongs to one task. er_gateway_on_mqtt_message()
 * may run on the MQTT task: it touches only atomics and thread-safe
 * hq_can_send().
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

#ifdef __cplusplus
extern "C" {
#endif

#define ER_GATEWAY_MAX_NODES 8u
#define ER_GATEWAY_TOPIC_MAX 160u
#define ER_GATEWAY_PAYLOAD_MAX 256u
#define ER_GATEWAY_DEVICE_ID_MAX (HQ_INTEGRATION_ID_MAX_LEN + 1u)
#define ER_GATEWAY_CHILD_QUEUE_SIZE 8u
#define ER_GATEWAY_CHILD_TPDOS_MAX HQ_INTEGRATION_ENTITIES_MAX
#define ER_GATEWAY_CHILD_EVENT_JSON_MAX 1024u

#ifndef CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE
#define CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE 4
#endif

#ifdef CONFIG_HQ_INTEGRATION_NONE
#define ER_GATEWAY_WITH_CHILDREN 0
#else
#define ER_GATEWAY_WITH_CHILDREN 1
#endif

typedef enum er_gateway_ident_state {
	ER_GATEWAY_IDENT_IDLE = 0,
	ER_GATEWAY_IDENT_QUEUED,
	ER_GATEWAY_IDENT_READING,
	ER_GATEWAY_IDENT_READY,
	ER_GATEWAY_IDENT_FAILED
} er_gateway_ident_state_t;

typedef bool (*er_gateway_publish_fn)(const char *topic, const char *payload,
				      int qos, bool retain, void *user);

typedef struct er_gateway_config {
	hq_can_t *can; /**< Started instance. */
	const char *site_id;
	const char *room_id;
	const char *device_id;
	/** Prefix for "<prefix>-<serial hex>" node ids; NULL: "node". */
	const char *node_device_prefix;
	er_gateway_publish_fn publish;
	void *publish_user;
	uint32_t heartbeat_period_ms; /**< CAN heartbeat; 0: 200 */
	uint16_t sdo_timeout_ms; /**< Per response timeout; 0: 100 */
	/**
	 * 0: the gateway is the game master and always sends the CAN heartbeat.
	 * Otherwise the heartbeat is forwarded only while the controller heartbeat
	 * from hq_integration_on_controller_heartbeat() is younger than this many
	 * milliseconds.
	 */
	uint32_t gm_timeout_ms;
	uint32_t node_timeout_ms; /**< Heartbeat/status timeout; 0: 3000 */
	/** Optional; default OSAL. Called from the CAN and MQTT tasks as well as
	 *  the stepping task, so it must be thread-safe. */
	uint32_t (*now_ms)(void *context);
	void *now_ms_context;
	/** Publish identified nodes through hq_integration child calls instead of
	 * the legacy puzzle topics. Also selected when publish is NULL. */
	bool use_child_devices;
	/** Generated device contracts used to decode and describe children. */
	const hq_can_gateway_device_t *devices;
	size_t device_count;
	/** Optional entity runtime for the gateway's own device-level commands.
	 * Must stay initialized until er_gateway_deinit(). */
	hq_entity_t *entity_device;
	/** Firmware version reported in each child's meta document. */
	const char *fw_version;
} er_gateway_config_t;

#if ER_GATEWAY_WITH_CHILDREN
typedef struct er_gateway_child_tpdo_state {
	bool valid;
	uint8_t length;
	uint8_t data[HAL_CAN_MAX_DATA_LEN];
	bool event_seq_valid;
	uint8_t event_seq;
	bool event_pending;
	uint8_t pending_seq;
	uint8_t pending_code;
	uint8_t pending_data[HQ_CAN_GATEWAY_EVENT_DATA_SIZE];
} er_gateway_child_tpdo_state_t;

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
#endif

typedef struct er_gateway_node {
	atomic_uint_least64_t packed; /* see er_gateway.c; 0: nothing seen */
	atomic_uint last_seen_ms;
	atomic_uint nmt_event; /* 0x100 | NMT state of the last heartbeat; 0: handled */
	atomic_bool ident_requested;
	bool published; /* step-private from here on */
	bool online;
	er_status_t status;
	uint32_t attempts_reported;
	uint8_t pending_events; /* ER_EVT_* not yet delivered */
	uint8_t node_id;
	uint32_t vendor_id;
	uint32_t product_code;
	uint32_t revision;
	uint32_t serial;
	char device_id[ER_GATEWAY_DEVICE_ID_MAX];
	er_gateway_ident_state_t ident_state;
	uint8_t ident_subindex;
	uint8_t ident_retries;
#if ER_GATEWAY_WITH_CHILDREN
	atomic_uintptr_t child_device;
	atomic_bool child_ready;
	atomic_bool child_command_ready;
	atomic_uint last_heartbeat_ms;
	atomic_bool heartbeat_seen;
	atomic_uint child_frame_head;
	atomic_uint child_frame_tail;
	hal_can_frame_t child_frames[ER_GATEWAY_CHILD_QUEUE_SIZE];
	er_gateway_child_tpdo_state_t child_tpdos[ER_GATEWAY_CHILD_TPDOS_MAX];
	hq_integration_child_t child;
	char contract_rev[9];
	bool child_added;
	bool child_online;
	bool child_online_valid;
	bool child_state_dirty;
	bool child_state_published;
	char child_last_state[HQ_INTEGRATION_STATE_MAX_BYTES + 1u];
	size_t child_initial_tpdo_index;
	size_t child_initial_field_index;
	bool child_initial_sdo_active;
	bool child_initial_sdo_done;
	size_t child_event_cursor;
	size_t child_event_tpdo_index;
	uint8_t child_event_subindex;
	bool child_event_verify;
	uint8_t child_event_verify_seq;
	uint8_t child_event_record[HQ_CAN_GATEWAY_EVENT_DATA_SIZE + 2u];
	uint32_t child_event_last_poll_ms;
	bool child_event_poll_valid;
	atomic_uint child_command_head;
	atomic_uint child_command_tail;
	er_gateway_command_slot_t child_commands[CONFIG_HQ_CAN_GATEWAY_CMD_QUEUE];
	bool child_command_active;
	bool game_command_pending;
#endif
} er_gateway_node_t;

typedef struct er_gateway {
	er_gateway_config_t config;
	er_gateway_node_t nodes[ER_NODE_ID_MAX + 1u]; /* indexed by node id */
	hq_can_consumer_t status_consumer;
	hq_can_consumer_t nmt_consumer;
#if ER_GATEWAY_WITH_CHILDREN
	hq_can_consumer_t child_consumer;
	bool child_consumer_active;
	atomic_flag child_command_lock;
	bool child_command_registered;
	bool controller_heartbeat_registered;
	bool entity_handler_registered;
	bool game_active;
	bool game_active_valid;
#endif
	CO_CANmodule_t sdo_can_module;
	CO_CANrx_t sdo_rx[ER_NODE_ID_MAX + 1u];
	CO_CANtx_t sdo_tx[ER_NODE_ID_MAX + 1u];
	CO_SDOclient_t sdo_client[ER_NODE_ID_MAX + 1u];
	uint32_t last_sdo_step_ms;
	bool sdo_stepped;
	uint32_t last_heartbeat_ms;
	bool heartbeat_sent;
	atomic_uint last_gm_ms;
	atomic_bool gm_seen;
	uint32_t event_seq;
	uint32_t boot_id; /* start time; keeps event_id unique across restarts */
	bool initialized;
} er_gateway_t;

bool er_gateway_init(er_gateway_t *gw, const er_gateway_config_t *config);
void er_gateway_deinit(er_gateway_t *gw);

/** Heartbeat, node identification, supervision and publication of changes. */
void er_gateway_step(er_gateway_t *gw);

/**
 * Feed one received MQTT message. Topics that do not belong to the gateway
 * are ignored. @return true when the message was a puzzle command that was
 * sent on the bus.
 */
bool er_gateway_on_mqtt_message(er_gateway_t *gw, const char *topic,
				const char *payload, size_t payload_len);

/** Fill @p topic with the wildcard filter the gateway needs subscribed. */
void er_gateway_command_filter(const er_gateway_t *gw, char *topic,
			       size_t capacity);
void er_gateway_gm_heartbeat_filter(const er_gateway_t *gw, char *topic,
				    size_t capacity);

#ifdef __cplusplus
}
#endif

#endif /* ER_GATEWAY_H */
