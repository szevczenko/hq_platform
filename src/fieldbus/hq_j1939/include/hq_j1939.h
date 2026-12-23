/**
 * @file hq_j1939.h
 * @brief SAE J1939 on top of the CAN service: address claim, PGN transmit and
 *        receive, and the multi-packet transport protocol (BAM, RTS/CTS).
 *
 * Scope
 * -----
 * The component is the communication mechanism only. It carries no catalogue
 * of PGNs: the application decides which parameter groups it sends and
 * receives and encodes their contents. It is a communication and I/O building
 * block and not a functional-safety element: it makes no claim to ISO 25119
 * or ISO 13849. ISOBUS (ISO 11783) is not covered.
 *
 * One #hq_j1939_t instance sits on one started #hq_can_t instance and is one
 * node (one NAME, one address) on that bus. All state lives in the caller's
 * storage; nothing is allocated.
 *
 * Address claim (J1939-81)
 * ------------------------
 * hq_j1939_start() claims the preferred address and waits claim_wait_ms
 * (250 ms by default) for a contender. Of two nodes that claim the same
 * address the one with the numerically lower NAME keeps it. A node that loses
 * and is arbitrary-address-capable (NAME bit 63) takes the next address in
 * 128..247 it has not seen claimed; otherwise it reports
 * #HQ_J1939_CLAIM_CANNOT_CLAIM and stays silent. Requests for the address
 * claim are answered. Nothing but the claim itself is sent before the address
 * is claimed.
 *
 * Multi-packet transport (J1939-21)
 * ---------------------------------
 * A message of 9 .. HQ_J1939_MAX_MESSAGE bytes is sent as BAM to the global
 * address and as RTS/CTS to a specific address. One outgoing transfer runs at
 * a time (#HQ_J1939_ERR_BUSY otherwise); up to HQ_J1939_RX_SESSIONS incoming
 * transfers run at once. The completion of an outgoing transfer is reported
 * through hq_j1939_config_t::on_tx_done.
 *
 * Threading and timing
 * --------------------
 * Received frames are processed on the hq_can receive task. Everything that
 * depends on time (claim wait, BAM pacing, protocol timeouts, outgoing
 * transfers) advances in hq_j1939_poll(), which the owner calls from one task
 * at least every 10 ms. hq_j1939_send(), hq_j1939_request() and the getters
 * may be called from any task. Callbacks run without the instance lock, so
 * they may call back into the instance, but they must not block. The clock
 * injected through hq_j1939_config_t::now_ms is called from several tasks and
 * must be thread-safe.
 */

#ifndef HQ_J1939_H
#define HQ_J1939_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_can.h"
#include "hq_config.h"
#include "osal_mutex.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Longest message that can be sent or received (CONFIG_HQ_J1939_MAX_MESSAGE). */
#define HQ_J1939_MAX_MESSAGE ((size_t)CONFIG_HQ_J1939_MAX_MESSAGE)
/** Incoming multi-packet transfers at once (CONFIG_HQ_J1939_RX_SESSIONS). */
#define HQ_J1939_RX_SESSIONS ((size_t)CONFIG_HQ_J1939_RX_SESSIONS)
/** Protocol limit of a transport-protocol message. */
#define HQ_J1939_TP_MAX_MESSAGE 1785u

#define HQ_J1939_ADDRESS_NULL 254u /**< Source of a node without an address. */
#define HQ_J1939_ADDRESS_GLOBAL 255u /**< Destination of a broadcast. */

#define HQ_J1939_PRIORITY_DEFAULT 6u

/** Parameter groups the stack itself uses. */
#define HQ_J1939_PGN_REQUEST 0x00EA00u /* 59904 */
#define HQ_J1939_PGN_ADDRESS_CLAIMED 0x00EE00u /* 60928 */
#define HQ_J1939_PGN_TP_CM 0x00EC00u /* 60416 */
#define HQ_J1939_PGN_TP_DT 0x00EB00u /* 60160 */

typedef enum hq_j1939_result {
	HQ_J1939_OK = 0,
	HQ_J1939_ERR_INVALID_ARGUMENT = -1,
	HQ_J1939_ERR_STATE = -2, /**< Wrong lifecycle state. */
	HQ_J1939_ERR_NOT_CLAIMED = -3, /**< No address claimed yet (or lost). */
	HQ_J1939_ERR_BUSY = -4, /**< An outgoing transfer is running. */
	HQ_J1939_ERR_TOO_LONG = -5, /**< Longer than HQ_J1939_MAX_MESSAGE. */
	HQ_J1939_ERR_NO_RESOURCE = -6, /**< Lock or consumer could not be created. */
	HQ_J1939_ERR_CAN = -7, /**< hq_can refused the frame (queue full, bus-off). */
	HQ_J1939_ERR_ABORTED = -8, /**< Transfer aborted by the receiver. */
	HQ_J1939_ERR_TIMEOUT = -9 /**< Transfer timed out. */
} hq_j1939_result_t;

typedef enum hq_j1939_claim_state {
	HQ_J1939_CLAIM_IDLE = 0, /**< Not started. */
	HQ_J1939_CLAIM_CLAIMING, /**< Claimed, waiting for a contender. */
	HQ_J1939_CLAIM_CLAIMED, /**< The address is ours. */
	HQ_J1939_CLAIM_CANNOT_CLAIM /**< Lost and no other address available. */
} hq_j1939_claim_state_t;

/** 64-bit NAME of the node; the numerically lower NAME wins a conflict. */
typedef uint64_t hq_j1939_name_t;

/** The fields of a NAME (J1939-81 table 1). */
typedef struct hq_j1939_name_fields {
	uint32_t identity_number; /**< 21 bits */
	uint16_t manufacturer_code; /**< 11 bits */
	uint8_t ecu_instance; /**< 3 bits */
	uint8_t function_instance; /**< 5 bits */
	uint8_t function; /**< 8 bits */
	uint8_t vehicle_system; /**< 7 bits */
	uint8_t vehicle_system_instance; /**< 4 bits */
	uint8_t industry_group; /**< 3 bits */
	bool arbitrary_address_capable;
} hq_j1939_name_fields_t;

hq_j1939_name_t hq_j1939_name_pack(const hq_j1939_name_fields_t *fields);

/** One received message. @c data is valid only during the callback. */
typedef struct hq_j1939_msg {
	uint32_t pgn; /**< 18 bits; for a destination-specific PGN the low byte is 0. */
	uint8_t priority;
	uint8_t source;
	uint8_t destination; /**< Own address or #HQ_J1939_ADDRESS_GLOBAL. */
	const uint8_t *data;
	size_t length;
} hq_j1939_msg_t;

typedef struct hq_j1939 hq_j1939_t;

/**
 * Every received message except those the stack consumes itself (address
 * claim, request for address claim, transport protocol). Runs on the hq_can
 * receive task, or inside hq_j1939_poll() for the completion of a transfer.
 */
typedef void (*hq_j1939_rx_cb_t)(hq_j1939_t *j, const hq_j1939_msg_t *msg,
				 void *user);

/** Outcome of an outgoing multi-packet transfer. */
typedef void (*hq_j1939_tx_done_cb_t)(hq_j1939_t *j, uint32_t pgn,
				      hq_j1939_result_t result, void *user);

/** Called when the claim state changes; @p address is valid when CLAIMED. */
typedef void (*hq_j1939_claim_cb_t)(hq_j1939_t *j, hq_j1939_claim_state_t state,
				    uint8_t address, void *user);

typedef struct hq_j1939_config {
	hq_can_t *can; /**< Started instance. */
	hq_j1939_name_t name;
	uint8_t preferred_address; /**< 0 .. 253 */
	uint32_t claim_wait_ms; /**< 0: 250 */
	hq_j1939_rx_cb_t on_message;
	void *on_message_user;
	hq_j1939_tx_done_cb_t on_tx_done;
	void *on_tx_done_user;
	hq_j1939_claim_cb_t on_claim;
	void *on_claim_user;
	/** Thread-safe millisecond clock (32-bit, wrapping); 0: OSAL time. */
	uint32_t (*now_ms)(void *context);
	void *now_ms_context;
} hq_j1939_config_t;

/** Statistics for diagnostics. */
typedef struct hq_j1939_info {
	hq_j1939_claim_state_t claim_state;
	uint8_t address; /**< HQ_J1939_ADDRESS_NULL unless claimed. */
	uint32_t rx_messages; /**< Messages delivered to on_message. */
	uint32_t tx_messages; /**< Messages accepted for sending. */
	uint32_t rx_tp_completed;
	uint32_t rx_tp_aborted; /**< Incoming transfers dropped (timeout, error, no session). */
	uint32_t tx_tp_failed;
} hq_j1939_info_t;

/* Internal storage: public only so the caller can place it in static memory. */
typedef struct hq_j1939_rx_session {
	bool used;
	bool bam;
	bool delivering; /* the completed message is being handed to the user */
	uint8_t source;
	uint8_t destination;
	uint8_t priority;
	uint8_t packets;
	uint8_t next_seq;
	uint16_t size;
	uint32_t pgn;
	uint32_t deadline_ms;
	uint8_t data[CONFIG_HQ_J1939_MAX_MESSAGE];
} hq_j1939_rx_session_t;

typedef enum hq_j1939_tx_phase {
	HQ_J1939_TX_NONE = 0,
	HQ_J1939_TX_ANNOUNCE, /* BAM/RTS still to be sent */
	HQ_J1939_TX_WAIT_CTS,
	HQ_J1939_TX_SEND_DATA,
	HQ_J1939_TX_WAIT_ACK
} hq_j1939_tx_phase_t;

typedef struct hq_j1939_tx_session {
	hq_j1939_tx_phase_t phase;
	bool bam;
	uint8_t destination;
	uint8_t priority;
	uint8_t packets;
	uint8_t next_seq; /* next data packet to send, 1-based */
	uint8_t cts_left; /* packets still allowed by the last CTS */
	uint16_t size;
	uint32_t pgn;
	uint32_t deadline_ms; /* protocol timeout */
	uint32_t next_send_ms; /* BAM pacing */
	uint8_t data[CONFIG_HQ_J1939_MAX_MESSAGE];
} hq_j1939_tx_session_t;

struct hq_j1939 {
	hq_j1939_config_t config;
	osal_mutex_id_t lock;
	hq_can_consumer_t consumer;
	int state; /* 0 unused, 1 initialized, 2 started */
	hq_j1939_claim_state_t claim_state;
	uint8_t address;
	uint32_t claim_deadline_ms;
	uint32_t seen_claims[8]; /* bitmap of addresses claimed by others */
	hq_j1939_info_t info;
	hq_j1939_tx_session_t tx;
	hq_j1939_rx_session_t rx[CONFIG_HQ_J1939_RX_SESSIONS];
};

/** @brief Defaults: claim wait 250 ms, OSAL clock, preferred address 128. */
void hq_j1939_config_default(hq_j1939_config_t *config, hq_can_t *can,
			     hq_j1939_name_t name);

/** @brief Prepare an instance (storage must be zeroed or deinitialized). */
hq_j1939_result_t hq_j1939_init(hq_j1939_t *j, const hq_j1939_config_t *config);
hq_j1939_result_t hq_j1939_deinit(hq_j1939_t *j);

/** @brief Subscribe to the bus and start the address claim. */
hq_j1939_result_t hq_j1939_start(hq_j1939_t *j);
/** @brief Unsubscribe and drop every transfer. The address is released. */
hq_j1939_result_t hq_j1939_stop(hq_j1939_t *j);

/** @brief Advance time-dependent work; see "Threading and timing". */
void hq_j1939_poll(hq_j1939_t *j);

/**
 * @brief Send a parameter group.
 *
 * @param pgn         18-bit PGN. For a destination-specific PGN (PDU format
 *                    below 240) the low byte must be 0 and @p destination is
 *                    used. For the others (PDU2) a single frame is a
 *                    broadcast and @p destination is ignored; a multi-packet
 *                    message to a specific address uses RTS/CTS.
 * @param priority    0 (highest) .. 7.
 * @param destination Address or #HQ_J1939_ADDRESS_GLOBAL.
 * @param data,length Up to 8 bytes go in one frame; up to
 *                    HQ_J1939_MAX_MESSAGE bytes use the transport protocol
 *                    (the data is copied; the call returns at once).
 */
hq_j1939_result_t hq_j1939_send(hq_j1939_t *j, uint32_t pgn, uint8_t priority,
				uint8_t destination, const uint8_t *data,
				size_t length);

/** @brief Ask @p destination (or everyone) to send @p pgn (PGN 59904). */
hq_j1939_result_t hq_j1939_request(hq_j1939_t *j, uint32_t pgn,
				   uint8_t destination);

hq_j1939_result_t hq_j1939_get_info(hq_j1939_t *j, hq_j1939_info_t *info);

const char *hq_j1939_claim_state_name(hq_j1939_claim_state_t state);

#ifdef __cplusplus
}
#endif

#endif /* HQ_J1939_H */
