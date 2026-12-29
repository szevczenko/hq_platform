/**
 *******************************************************************************
 * @file    mqtt_app.h
 * @author  Dmytro Shevchenko
 * @brief   MQTT application layer
 *******************************************************************************
 */

#ifndef MQTT_APP_H
#define MQTT_APP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mqtt_config.h"

typedef void (*mqtt_message_callback_t)(const char *topic, const char *message,
					size_t message_len);

typedef enum {
	MQTT_DISCONNECT_REASON_REMOTE_CLOSE = 0,
	MQTT_DISCONNECT_REASON_ERROR,
	MQTT_DISCONNECT_REASON_EXPLICIT
} mqtt_disconnect_reason_t;

typedef enum {
	MQTT_CONNECT_FAILURE_REASON_CONNECT_CREATE_FAILED = 0,
	MQTT_CONNECT_FAILURE_REASON_CONNACK_REJECTED,
	MQTT_CONNECT_FAILURE_REASON_TRANSPORT_ERROR,
	MQTT_CONNECT_FAILURE_REASON_CONFIG_REJECTED,
	MQTT_CONNECT_FAILURE_REASON_AUTH_REJECTED
} mqtt_connect_failure_reason_t;

typedef void (*mqtt_connect_callback_t)(void);
typedef void (*mqtt_disconnect_callback_t)(mqtt_disconnect_reason_t reason);
typedef void (*mqtt_connect_failure_callback_t)(
	mqtt_connect_failure_reason_t reason);

/**
 * @brief Snapshot of the transport configuration the apply-config handler
 * would use for its reconnect.
 *
 * The snapshot is captured immediately before the reconnect decision and is
 * passed to the configuration-owner validation callback (see
 * mqtt_app_set_config_validation_callback()).  It contains owned copies of
 * the exact values the reconnect would use: the broker address and client
 * identifier, the SSL flag, skip-verify, and the certificate sources/values
 * (a file path for MQTT_CERT_SOURCE_FILE_PATH or the raw PEM text for
 * MQTT_CERT_SOURCE_RAW) and the resolved PEM material captured by the
 * transport.
 *
 * The platform guarantees that a reconnect approved through this gate uses
 * these validated values and never rereads the mutable mqtt_config state, so
 * a concurrent setter cannot swap in unvalidated values between approval and
 * the transport actually using them.  The pointer fields are owned by the
 * platform and remain valid only for the duration of the callback.
 */
typedef struct {
	const char *address;
	const char *client_id;
	bool ssl_enabled;
	bool skip_verify;
	mqtt_cert_source_t cert_source;
	const char *cert_value;
	const char *cert_resolved;
	mqtt_cert_source_t client_cert_source;
	const char *client_cert_value;
	const char *client_cert_resolved;
	mqtt_cert_source_t client_key_source;
	const char *client_key_value;
	const char *client_key_resolved;
} mqtt_config_snapshot_t;

/**
 * @brief Configuration-owner validation callback.
 *
 * Returns true to allow the apply-config handler to reconnect with the
 * candidate snapshot, or false to reject it.  The platform is policy-neutral:
 * it never interprets the fields itself, it only provides the gate and the
 * failure observer.
 */
typedef bool (*mqtt_config_validation_callback_t)(
	const mqtt_config_snapshot_t *candidate);

/** What the broker said about a registered subscription. */
typedef enum {
	/** No subscription is registered for the topic. */
	MQTT_SUBSCRIPTION_NONE = 0,
	/** Registered; no SUBACK was received on the current connection. */
	MQTT_SUBSCRIPTION_PENDING,
	/** The broker granted the subscription. */
	MQTT_SUBSCRIPTION_ACTIVE,
	/**
	 * The broker refused the subscription (SUBACK failure code, for example
	 * an ACL). It is sent again on the next reconnect and stays refused
	 * until the broker grants it.
	 */
	MQTT_SUBSCRIPTION_REFUSED
} mqtt_subscription_state_t;

typedef struct {
	uint16_t keepalive_sec;
	uint32_t reconnect_initial_delay_ms;
	uint32_t reconnect_max_delay_ms;
	bool reconnect_exponential_backoff;
} mqtt_connection_policy_t;

/** Maximum will topic length, excluding the terminating NUL. */
#define MQTT_APP_WILL_TOPIC_MAX_LEN 256u
/** Maximum will payload length, excluding the terminating NUL. */
#define MQTT_APP_WILL_PAYLOAD_MAX_LEN 128u

/**
 * @brief Bounded description of the broker last will (LWT).
 *
 * A will is a CONNECT property: the broker publishes it on the will topic
 * when the session ends without an MQTT DISCONNECT (link loss, reset,
 * keepalive expiry) and never publishes it after a clean DISCONNECT, which is
 * exactly what mqtt_app_deinit() sends.  It is a property of the MQTT
 * *consumer* (for example the Home Assistant availability topic), not broker
 * configuration: it is deliberately kept out of mqtt_config and out of
 * mqtt_config_snapshot_t.
 */
typedef struct {
	/** Will topic; required and must be non-empty. */
	const char *topic;
	/**
	 * Will payload.  May be NULL (an empty payload) or empty; a zero-length
	 * retained payload is how MQTT deletes a retained message.
	 */
	const char *payload;
	/** Will QoS: 0 or 1, like mqtt_app_post_data(). */
	int qos;
	/** Retain the will on the broker (required for an availability topic). */
	bool retain;
} mqtt_will_t;

void mqtt_app_init(void);
void mqtt_app_deinit(void);

/**
 * @brief Publish a message, optionally flagged as retained.
 *
 * `retain` maps to the MQTT PUBLISH retain flag: the broker keeps the message
 * as the retained message of `topic` and delivers it to later subscribers.
 * An empty payload with `retain = true` deletes the retained message.
 */
bool mqtt_app_publish(const char *topic, const char *message, int qos,
		      bool retain);

/** Tracked publications that can await their PUBACK at the same time. */
#define MQTT_APP_TRACKED_PUBLISHES_MAX 24

/** Identity of a tracked publication; 0 is never one. */
typedef uint32_t mqtt_publish_ticket_t;

/** What happened to a tracked publication. */
typedef enum {
	/** Queued or sent; the PUBACK has not arrived. */
	MQTT_PUBLISH_PENDING = 0,
	/** The broker acknowledged it. */
	MQTT_PUBLISH_DELIVERED,
	/** The session ended first (or the ticket is unknown): the broker may
	 *  never have received it. */
	MQTT_PUBLISH_LOST,
} mqtt_publish_state_t;

/**
 * Like mqtt_app_publish() with QoS 1, and remember what becomes of it.
 *
 * A successful mqtt_app_publish() only means the publication was queued: the
 * transport thread discards it when the session is gone by then.
 *
 * @return false when it was not queued, also when
 *         #MQTT_APP_TRACKED_PUBLISHES_MAX publications are pending.
 */
bool mqtt_app_publish_tracked(const char *topic, const char *message,
			      bool retain, mqtt_publish_ticket_t *out_ticket);

/**
 * State of a tracked publication. A result other than #MQTT_PUBLISH_PENDING is
 * reported once: the ticket is forgotten with it. A finished ticket that is not
 * asked for can be forgotten when its room is needed, and then reads as
 * #MQTT_PUBLISH_LOST. mqtt_app_deinit() forgets every ticket.
 */
mqtt_publish_state_t mqtt_app_publish_state(mqtt_publish_ticket_t ticket);

/**
 * Forget a tracked publication whose result nobody will ask for, pending or
 * not, and give its room back. The publication itself is not cancelled.
 */
void mqtt_app_publish_release(mqtt_publish_ticket_t ticket);

/** Equivalent to mqtt_app_publish(..., retain = false). */
bool mqtt_app_post_data(const char *topic, const char *message, int qos);
bool mqtt_app_is_connected(void);

bool mqtt_app_subscribe(const char *topic, int qos,
			mqtt_message_callback_t callback, uint32_t timeout_ms);
bool mqtt_app_unsubscribe(const char *topic, uint32_t timeout_ms);

/**
 * @brief Register a subscription that survives reconnects.
 *
 * Unlike mqtt_app_subscribe(), this call never waits for a SUBACK: it
 * registers the subscription in owned module state and returns immediately.
 * The transport sends the SUBSCRIBE immediately when a session is already
 * connected, otherwise on the next connection; every (re)connect re-sends all
 * registered persistent subscriptions.
 *
 * It is safe to call from any context, including before mqtt_app_init() and
 * from a connect callback (where the blocking mqtt_app_subscribe() would
 * deadlock on the transport poll thread).  Registration is idempotent: the
 * same topic updates the callback and QoS in place and re-sends the SUBSCRIBE
 * when a session is already connected, so a QoS change takes effect without a
 * reconnect.
 *
 * The registration is consumer ownership state (like the will), so it is not
 * discarded by mqtt_app_deinit(); the consumer that no longer wants it calls
 * mqtt_app_unsubscribe_persistent().
 *
 * Returns false on invalid arguments (NULL/empty topic, NULL callback, topic
 * longer than the platform bound) or when no subscription slot is free.
 */
bool mqtt_app_subscribe_persistent(const char *topic, int qos,
				   mqtt_message_callback_t callback);

/**
 * @brief Remove a persistent subscription.
 *
 * Non-blocking: removes the registration so it is not re-sent on later
 * connects, and sends an UNSUBSCRIBE if a session is connected.  Returns
 * false when the topic is not registered as a persistent subscription.
 */
bool mqtt_app_unsubscribe_persistent(const char *topic);

/**
 * @brief State of the subscription registered for exactly @p topic (the filter
 * as it was passed to the subscribe call).
 *
 * Non-blocking and callable from any thread.
 */
mqtt_subscription_state_t mqtt_app_subscription_state(const char *topic);

/**
 * @brief Register the product/client MQTT lifecycle callbacks.
 *
 * These callbacks are owned by the MQTT consumer (for example ThingsBoard)
 * and may be replaced at any time.  They are invoked on the transport poll
 * thread and are always invoked IN ADDITION to the platform safety observer
 * (see mqtt_app_set_safety_callbacks()).
 */
void mqtt_app_set_connect_callback(mqtt_connect_callback_t cb);
void mqtt_app_set_disconnect_callback(mqtt_disconnect_callback_t cb);
void mqtt_app_set_connect_failure_callback(mqtt_connect_failure_callback_t cb);

/**
 * @brief Register the platform safety observer for MQTT lifecycle events.
 *
 * The three callbacks are fan-out observers: each one is invoked IN ADDITION
 * to (never instead of) the product/client callbacks above.  A later
 * mqtt_app_set_connect_callback() / set_disconnect_callback() /
 * set_connect_failure_callback() call can only replace the client slot, so
 * ThingsBoard (or any other MQTT consumer) can neither overwrite nor
 * silently inherit the safety observer slot.
 *
 * Registration is idempotent (a repeated call simply replaces the whole
 * safety set) and thread-safe, and is legal before mqtt_app_init() and while
 * the transport is stopped.  All three callbacks run on the transport poll
 * thread and must not block.
 *
 * Only the platform safety owner (the designated configuration owner, e.g.
 * the verified-TLS product component) should call this API.
 */
void mqtt_app_set_safety_callbacks(mqtt_connect_callback_t connect_cb,
				   mqtt_disconnect_callback_t disconnect_cb,
				   mqtt_connect_failure_callback_t failure_cb);

/**
 * @brief Register the configuration-owner validation gate.
 *
 * Lets a designated configuration owner (for example the verified-TLS product
 * component) veto the generic apply-config reconnect path
 * (mqtt_config_save() -> MQTT_CMD_TYPE_APPLY_CONFIG).  The callback is
 * invoked on the transport poll thread, from the apply-config handler, before
 * the transport is disconnected/reconnected, with a snapshot of the exact
 * values the reconnect would use (see mqtt_config_snapshot_t).
 *
 * The gate is fail-closed: the apply-config handler reconnects only when a
 * validation callback is registered AND returns true.  Returning false (or
 * having no callback registered) rejects the update: the handler skips the
 * reconnect, notifies the failure observer with
 * MQTT_CONNECT_FAILURE_REASON_CONFIG_REJECTED and leaves the transport
 * disconnected.  A rejected update never reconnects with the mutated values.
 *
 * The platform is policy-neutral: it only provides the gate and the observer
 * hooks; the verified-TLS policy itself belongs to the registering owner.
 * Registration is idempotent and thread-safe, and may be performed before
 * mqtt_app_init().
 */
void mqtt_app_set_config_validation_callback(
	mqtt_config_validation_callback_t cb);

/**
 * @brief Register (or clear) the broker last will of the MQTT consumer.
 *
 * The platform copies the description into owned, bounded buffers
 * (MQTT_APP_WILL_TOPIC_MAX_LEN / MQTT_APP_WILL_PAYLOAD_MAX_LEN): the caller
 * keeps ownership of the strings it passes in, and may free or reuse them
 * immediately.  Passing NULL clears the will.
 *
 * The call is rejected without touching any state (`false`, no partial
 * update: the previously registered will, if any, stays in effect) when
 * `will` is non-NULL and
 *   * `will->topic` is NULL or empty or longer than
 *     MQTT_APP_WILL_TOPIC_MAX_LEN,
 *   * the payload (NULL counts as empty) is longer than
 *     MQTT_APP_WILL_PAYLOAD_MAX_LEN,
 *   * `will->qos` is neither 0 nor 1.
 *
 * Ownership pattern (identical to the configuration-owner setters above):
 *   * ONE OWNER AT A TIME.  The will belongs to the MQTT consumer that owns
 *     the MQTT session, not to the platform and not to the broker
 *     configuration.  A later call replaces or clears the WHOLE will, so an
 *     integration that deinitializes must call
 *     mqtt_app_set_will(NULL) after its own final publication and before
 *     mqtt_app_deinit(); otherwise a subsequent session (another image, or a
 *     second consumer) would silently inherit the previous owner's will.
 *   * Thread-safe and idempotent; the same values registered twice leave
 *     exactly one will.
 *   * Legal before mqtt_app_init() (the usual place: an integration registers
 *     its will before the first connect) and at any time while the transport
 *     is stopped.
 *
 * A will is a CONNECT property, so a call that arrives while a session is
 * live does not and cannot alter that session: the registered will takes
 * effect on the next connect and is never applied retroactively.  The
 * platform does not silently defer it as a pending update either - the next
 * connect simply uses whatever is registered when it runs.
 *
 * A clean mqtt_app_deinit() sends an MQTT DISCONNECT and waits (bounded) for
 * the transport to flush it and close the session before it stops the
 * transport, so the broker does NOT publish the will in that case (MQTT
 * 3.1.1, section 3.1.2.5); only an unclean termination does.  The wait bounds
 * a peer that never closes the connection; it never turns a clean shutdown
 * into an unclean one.
 *
 * The registration itself survives mqtt_app_deinit(): it is consumer
 * ownership state (like the observer registry), not a transport resource.
 * That is why clearing it is the consumer's deinitialization duty described
 * above and not something the platform does behind the owner's back.
 */
bool mqtt_app_set_will(const mqtt_will_t *will);

/* Must be called before mqtt_app_init() or while transport is fully stopped. */
void mqtt_app_set_connection_policy(const mqtt_connection_policy_t *policy);

#endif