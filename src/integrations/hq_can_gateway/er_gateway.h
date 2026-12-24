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
 *   receive  hq/v1/<site>/<room>/gm/heartbeat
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

#ifdef __cplusplus
extern "C" {
#endif

#define ER_GATEWAY_MAX_NODES 8u
#define ER_GATEWAY_TOPIC_MAX 160u
#define ER_GATEWAY_PAYLOAD_MAX 256u
#define ER_GATEWAY_DEVICE_ID_MAX 64u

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
	 * Otherwise the heartbeat is forwarded only while the MQTT game-master
	 * heartbeat is younger than this many milliseconds.
	 */
	uint32_t gm_timeout_ms;
	uint32_t node_timeout_ms; /**< No status for this long: offline; 0: 3000 */
	/** Optional; default OSAL. Called from the CAN and MQTT tasks as well as
	 *  the stepping task, so it must be thread-safe. */
	uint32_t (*now_ms)(void *context);
	void *now_ms_context;
} er_gateway_config_t;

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
} er_gateway_node_t;

typedef struct er_gateway {
	er_gateway_config_t config;
	er_gateway_node_t nodes[ER_NODE_ID_MAX + 1u]; /* indexed by node id */
	hq_can_consumer_t status_consumer;
	hq_can_consumer_t nmt_consumer;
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
