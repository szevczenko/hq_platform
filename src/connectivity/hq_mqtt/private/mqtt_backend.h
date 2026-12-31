/**
 *******************************************************************************
 * @file    mqtt_backend.h
 * @author  Dmytro Shevchenko
 * @brief   Private MQTT transport backend contract of the hq_mqtt component
 *******************************************************************************
 *
 * hq_mqtt owns the public, transport-independent MQTT API (mqtt_app.h and
 * mqtt_config.h).  This header is the internal boundary between that API and
 * the concrete transport backend selected by Kconfig
 * (CONFIG_HQ_MQTT_BACKEND_MONGOOSE today, an esp-mqtt backend later).
 *
 * Only the hq_mqtt implementation includes this header: the backend is a
 * private implementation detail, so a consumer of hq_mqtt never sees a backend
 * type (in particular, never mongoose.h).  A backend must not call any
 * mqtt_app_*() function: it reports transport events through the event
 * callback registered by mqtt_app, and it is driven only through the
 * operations declared here.
 *
 * Threading: every backend function and every event callback runs on the
 * transport poll thread (the Mongoose poll thread for the Mongoose backend),
 * except hq_mqtt_backend_wakeup(), which is called from application threads
 * to interrupt the poll thread so it drains the command queue.
 *******************************************************************************
 */

#ifndef HQ_MQTT_BACKEND_H
#define HQ_MQTT_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Opaque transport session (one MQTT client connection). */
typedef struct hq_mqtt_backend_session hq_mqtt_backend_session_t;

/** Transport events reported by a backend. */
typedef enum {
	/** The TCP/TLS session is open; TLS has not been applied yet. */
	HQ_MQTT_BACKEND_EVENT_TRANSPORT_OPEN = 0,
	/** CONNACK accepted: the broker session is usable. */
	HQ_MQTT_BACKEND_EVENT_CONNECTED,
	/** CONNACK refused: `connack_code` carries the broker return code. */
	HQ_MQTT_BACKEND_EVENT_CONNACK_REJECTED,
	/** The session was closed (by the peer, the transport or an abort). */
	HQ_MQTT_BACKEND_EVENT_CLOSED,
	/** Transport error on the session. */
	HQ_MQTT_BACKEND_EVENT_ERROR,
	/** PUBACK received. */
	HQ_MQTT_BACKEND_EVENT_PUBACK,
	/** SUBACK received. */
	HQ_MQTT_BACKEND_EVENT_SUBACK,
	/** UNSUBACK received. */
	HQ_MQTT_BACKEND_EVENT_UNSUBACK,
	/** Incoming PUBLISH; `topic`/`payload` are only valid during the call. */
	HQ_MQTT_BACKEND_EVENT_MESSAGE,
	/** The poll thread was woken up: drain the queued MQTT commands. */
	HQ_MQTT_BACKEND_EVENT_WAKEUP
} hq_mqtt_backend_event_type_t;

/** Transport event delivered to the MQTT layer. */
typedef struct {
	hq_mqtt_backend_event_type_t type;
	hq_mqtt_backend_session_t *session;
	uint8_t connack_code;
	/** Packet ID of the acknowledged packet (SUBACK/UNSUBACK/PUBACK). */
	uint16_t packet_id;
	/** SUBACK return code: the granted QoS, or a failure (>= 0x80). */
	uint8_t suback_code;
	const char *topic;
	size_t topic_len;
	const char *payload;
	size_t payload_len;
} hq_mqtt_backend_event_t;

/** Event callback registered by the MQTT layer before the backend starts. */
typedef void (*hq_mqtt_backend_event_cb_t)(const hq_mqtt_backend_event_t *event,
					   void *user);

/**
 * @brief Parameters of one MQTT connection attempt.
 *
 * The string pointers are borrowed: they must stay valid until the session is
 * closed, exactly like the configuration and candidate buffers that own them.
 *
 * The will fields describe the MQTT last will carried in the CONNECT packet:
 * the broker publishes `will_payload` on `will_topic` when the session ends
 * without an MQTT DISCONNECT.  A NULL or empty `will_topic` means "no will"
 * and a backend must then emit a CONNECT packet without the will flag and
 * without the will fields (byte-identical to a build without will support).
 * The will is a CONNECT property, so it is registered once per session; the
 * clean-disconnect path (hq_mqtt_backend_disconnect()) never publishes it.
 */
typedef struct {
	const char *address;
	const char *client_id;
	const char *username;
	const char *password;
	uint16_t keepalive_sec;
	bool clean_session;
	bool tls_skip_verify;
	const char *tls_ca_pem;
	const char *tls_client_cert_pem;
	const char *tls_client_key_pem;
	/** Will topic; NULL or empty disables the will entirely. */
	const char *will_topic;
	/** Will payload; NULL is treated as a zero-length payload. */
	const char *will_payload;
	/** Will QoS (0 or 1); ignored when will_topic is not set. */
	int will_qos;
	/** Retain flag of the will; ignored when will_topic is not set. */
	bool will_retain;
} hq_mqtt_backend_connect_opts_t;

/* ------------------------------------------------------------------------- */
/* Backend lifecycle                                                          */
/* ------------------------------------------------------------------------- */

/** Register the event callback (idempotent, must precede start()/connect()). */
void hq_mqtt_backend_set_event_handler(hq_mqtt_backend_event_cb_t cb,
				       void *user);

/**
 * @brief Start the backend transport service.
 *
 * Acquires the resources needed to run MQTT sessions on the poll thread (for
 * the Mongoose backend: the wakeup/control connection). Returns true once the
 * service is usable, false on timeout or failure.
 */
bool hq_mqtt_backend_start(void);

/** Stop the backend transport service and release its control resources. */
void hq_mqtt_backend_stop(void);

/* ------------------------------------------------------------------------- */
/* Session operations                                                         */
/* ------------------------------------------------------------------------- */

/**
 * @brief Open a new session and start the MQTT handshake.
 *
 * Runs on the poll thread and returns NULL when the session could not be
 * created; the MQTT layer treats that as a transport failure.
 */
hq_mqtt_backend_session_t *
hq_mqtt_backend_connect(const hq_mqtt_backend_connect_opts_t *opts);

/**
 * @brief Close a session without sending an MQTT DISCONNECT packet.
 *
 * The broker therefore treats this as an unclean termination and publishes
 * the will registered by the session's CONNECT.
 */
void hq_mqtt_backend_abort(hq_mqtt_backend_session_t *session);

/**
 * @brief Send an MQTT DISCONNECT packet and close the session.
 *
 * This is the spec-defined clean shutdown: the broker drops the session and
 * never publishes its will.
 */
void hq_mqtt_backend_disconnect(hq_mqtt_backend_session_t *session);

/**
 * @brief Send a PUBLISH.
 *
 * @param[out] packet_id  When non-NULL, receives the packet ID the PUBACK of a
 *                        QoS 1 publication will carry, 0 for QoS 0 or failure.
 *
 * @return false when the packet was not handed to the transport.
 */
bool hq_mqtt_backend_publish(hq_mqtt_backend_session_t *session,
			     const char *topic, const char *message, int qos,
			     bool retain, uint16_t *packet_id);

/**
 * @brief Send a SUBSCRIBE for `topic`.
 *
 * On success `packet_id` (when non-NULL) receives the packet ID that the
 * matching SUBACK will carry, so the caller can correlate acknowledgements.
 */
bool hq_mqtt_backend_subscribe(hq_mqtt_backend_session_t *session,
			       const char *topic, int qos,
			       uint16_t *packet_id);
/** Like subscribe: reports the UNSUBSCRIBE packet ID for UNSUBACK matching. */
bool hq_mqtt_backend_unsubscribe(hq_mqtt_backend_session_t *session,
				 const char *topic, uint16_t *packet_id);
bool hq_mqtt_backend_ping(hq_mqtt_backend_session_t *session);

/**
 * @brief Wake the transport poll thread so it drains the MQTT command queue.
 *
 * Safe to call from any thread and when the backend service is stopped.
 */
void hq_mqtt_backend_wakeup(void);

/* ------------------------------------------------------------------------- */
/* Test seam (functional tests only, never armed in production)               */
/* ------------------------------------------------------------------------- */

/**
 * @brief Gate SUBACK/UNSUBACK deliveries.
 *
 * The functional tests use this to control acknowledgement ordering and prove
 * that a blocking operation only completes on its own ACK.  The gate runs on
 * the poll thread and must not block.
 *
 * @param event The SUBACK/UNSUBACK event about to be delivered.
 * @return true to hold the event until hq_mqtt_backend_test_release_held_acks()
 *         runs, false to deliver it immediately.
 */
typedef bool (*hq_mqtt_backend_ack_gate_t)(const hq_mqtt_backend_event_t *event);

/** Install (or with NULL remove) the ACK gate. */
void hq_mqtt_backend_test_install_ack_gate(hq_mqtt_backend_ack_gate_t gate);

/**
 * @brief Gate WAKEUP deliveries.
 *
 * Lets a test keep the poll thread from draining the command queue, so it can
 * observe the ordering between a queued command and a registration recorded
 * before that command is dispatched.  The gate runs on the poll thread and
 * must not block.
 *
 * @param event The WAKEUP event about to be delivered.
 * @return true to hold the event until hq_mqtt_backend_test_release_held_acks()
 *         runs, false to deliver it immediately.
 */
void hq_mqtt_backend_test_install_wakeup_gate(
	hq_mqtt_backend_ack_gate_t gate);

/**
 * @brief Make the next @p count calls of hq_mqtt_backend_subscribe() fail
 * without sending anything.
 */
void hq_mqtt_backend_test_fail_subscribes(unsigned count);

/**
 * @brief Deliver the events held by the installed gates.
 *
 * Must run on the poll thread (e.g. via MongooseProcess_Invoke()).
 */
void hq_mqtt_backend_test_release_held_acks(void);

#endif /* HQ_MQTT_BACKEND_H */
