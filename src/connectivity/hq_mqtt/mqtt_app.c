#include "mqtt_app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hq_config.h"
#include "mqtt_backend.h"
#include "mqtt_config.h"
#include "mqtt_topic_filter.h"
#include "osal_bin_sem.h"
#include "osal_log.h"
#include "osal_mutex.h"
#include "osal_queue.h"
#include "osal_task.h"
#include "osal_timer.h"

#define RETRY_COUNT 3
#ifndef CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS
#define CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS 10
#endif
#define MAX_SUBSCRIPTIONS CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS
#define TIMEOUT_DEFAULT_MS 5000
#define DEFAULT_KEEPALIVE_SEC 60U
#define DEFAULT_RECONNECT_INITIAL_DELAY_MS 30000U
#define DEFAULT_RECONNECT_MAX_DELAY_MS 300000U
#define MIN_KEEPALIVE_SEC 15U
#define MAX_KEEPALIVE_SEC 1200U
#define MIN_RECONNECT_DELAY_MS 1000U
#define MAX_RECONNECT_DELAY_MS 3600000U
#define MIN_PING_INTERVAL_MS 1000U
#define COMMAND_QUEUE_SIZE 8
#define MQTT_APP_TOPIC_MAX_LEN 256
/* Bound of one published or received message, kept in lock-step with
 * HA_DISCOVERY_PAYLOAD_MAX_BYTES (ha_discovery.h): a dimmable Home Assistant
 * light discovery document is larger than the 512 bytes of the on/off switch
 * document, and a discovery document that no publication can carry would not
 * be publishable at all. Profile-tunable (CONFIG_MQTT_APP_MESSAGE_MAX_LEN), so
 * a RAM-constrained image can keep a smaller bound. */
#ifndef CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#define CONFIG_MQTT_APP_MESSAGE_MAX_LEN 1536
#endif
#define MQTT_APP_MESSAGE_MAX_LEN CONFIG_MQTT_APP_MESSAGE_MAX_LEN
/* Bound of the wait for the transport to really close a session that was just
 * sent an MQTT DISCONNECT (see mqtt_app_deinit()). */
#define MQTT_CLEAN_CLOSE_TIMEOUT_MS 2000U

/* Command types for the wakeup queue */
typedef enum {
	MQTT_CMD_TYPE_CONNECT = 0,
	MQTT_CMD_TYPE_DISCONNECT,
	MQTT_CMD_TYPE_APPLY_CONFIG,
	MQTT_CMD_TYPE_PUBLISH,
	MQTT_CMD_TYPE_SUBSCRIBE,
	MQTT_CMD_TYPE_UNSUBSCRIBE,
	MQTT_CMD_TYPE_PING,
	MQTT_CMD_TYPE_PUBACK_TIMEOUT,
	MQTT_CMD_TYPE_SUBACK_TIMEOUT,
	MQTT_CMD_TYPE_UNSUBACK_TIMEOUT,
	MQTT_CMD_TYPE_SHUTDOWN
} mqtt_cmd_type_t;

typedef struct {
	mqtt_cmd_type_t type;
	char topic[MQTT_APP_TOPIC_MAX_LEN];
	char message[MQTT_APP_MESSAGE_MAX_LEN];
	int qos;
	bool retain;
	/* Position in the shared registration/command sequence (0 = unordered
	 * internal command).  The poll thread replays persistent intents up to
	 * this order before dispatching the command, so a persistent change
	 * issued after a queued command cannot overtake it. */
	uint32_t order;
} mqtt_cmd_t;

typedef struct {
	char topic[MQTT_APP_TOPIC_MAX_LEN];
	int qos;
	mqtt_message_callback_t callback;
	bool active;
	bool persistent;
	bool needs_subscribe;
	/* mqtt_subscription_state_t of a registered entry. */
	uint8_t ack_state;
	/* Packet ID of the SUBSCRIBE that awaits its SUBACK, 0 when none. */
	uint16_t packet_id;
	/* Registration identity: bumped on every (re)registration so a stale
	 * completion (a blocking ACK or its timeout) can detect that the
	 * registration it refers to was replaced in the meantime. */
	uint32_t generation;
} mqtt_subscription_t;

typedef struct {
	char topic[MQTT_APP_TOPIC_MAX_LEN];
	bool active;
	/* Position in the shared registration/command sequence. */
	uint32_t order;
} mqtt_pending_unsub_t;

typedef struct {
	bool initialized;
	bool connected;
	hq_mqtt_backend_session_t *session;
	char pending_subscribe_topic[MQTT_APP_TOPIC_MAX_LEN];
	char pending_unsubscribe_topic[MQTT_APP_TOPIC_MAX_LEN];
	char publish_topic[MQTT_APP_TOPIC_MAX_LEN];
	char publish_message[MQTT_APP_MESSAGE_MAX_LEN];
	int retries;
	uint16_t keepalive_sec;
	uint32_t reconnect_initial_delay_ms;
	uint32_t reconnect_max_delay_ms;
	bool reconnect_exponential_backoff;
	uint32_t reconnect_attempt;
	bool reconnect_enabled;
	bool shutdown_requested;
	/* Session this side asked the backend to close and whose close the
	 * transport has not reported yet (see handle_cmd_shutdown()). */
	hq_mqtt_backend_session_t *closing_session;
	bool shutdown_awaiting_close;
} mqtt_state_t;

typedef struct {
	osal_timer_id_t puback;
	osal_timer_id_t suback;
	osal_timer_id_t unsuback;
	osal_timer_id_t reconnect;
	osal_timer_id_t ping;
} mqtt_timers_t;

typedef struct {
	osal_queue_id_t cmd_queue;
	osal_bin_sem_id_t puback;
	osal_bin_sem_id_t suback;
	osal_bin_sem_id_t unsuback;
	osal_bin_sem_id_t shutdown_sem;
} mqtt_sync_t;

typedef struct {
	bool puback_received;
	bool suback_received;
	bool unsuback_received;
	bool suback_pending;
	uint16_t suback_packet_id;
	bool unsuback_pending;
	uint16_t unsuback_packet_id;
} mqtt_ack_flags_t;

typedef struct {
	mqtt_connect_callback_t connect_cb;
	mqtt_disconnect_callback_t disconnect_cb;
	mqtt_connect_failure_callback_t connect_failure_cb;
} mqtt_callbacks_t;

/* The safety observer is deliberately separate from the replaceable client
 * callback set.  ThingsBoard may own the latter, but it cannot disable the
 * platform fail-off observer. */
static mqtt_callbacks_t mqtt_safety_callbacks = { 0 };

/* Configuration-owner validation gate (see mqtt_app_set_config_validation_-
 * callback()).  The platform is policy-neutral: it never interprets the
 * configuration, it only requires that a designated owner registered a
 * validator AND that the validator approved the update.  NULL (no registered
 * owner) means the apply-config gate fails closed, so an unvalidated mutated
 * configuration can never reach the transport. */
static mqtt_config_validation_callback_t mqtt_config_validator = NULL;

/* Guards the callback sets and the validator against concurrent readers
 * (transport poll thread) and writers (registration thread).  Created lazily
 * on first registration so registration stays legal before mqtt_app_init()
 * and while the transport is stopped; never deleted, because the observer
 * set is module ownership state, not a transport resource.
 *
 * Initialization is synchronized once: mqtt_registry_lock_state is published
 * with a compare-and-swap plus a full memory barrier (the same pattern
 * the Mongoose backend uses for its own mutex bootstrap), so concurrent first
 * registrations observe a single published mutex instead of racing on a
 * plain non-atomic pointer.  If mutex creation fails, callers refuse the
 * registration rather than silently proceed without synchronization. */
static osal_mutex_id_t mqtt_registry_lock = NULL;
static volatile uint8_t mqtt_registry_lock_state =
	0; /* 0=uninit,1=creating,2=ready */

/* A publication of mqtt_app_publish_tracked(). */
typedef struct {
	/* 0 marks a free entry. */
	mqtt_publish_ticket_t ticket;
	/* Packet ID the PUBACK will carry, 0 while it is not sent. */
	uint16_t packet_id;
	/* mqtt_publish_state_t. */
	uint8_t state;
} mqtt_tracked_publish_t;

/* Guarded by mqtt_sub_lock, like the sequence its tickets are taken from. */
static mqtt_tracked_publish_t mqtt_tracked[MQTT_APP_TRACKED_PUBLISHES_MAX];

static mqtt_state_t mqtt_state = { 0 };
static mqtt_timers_t mqtt_timers = { 0 };
static mqtt_sync_t mqtt_sync = { 0 };
static mqtt_ack_flags_t mqtt_acks = { 0 };
static mqtt_callbacks_t mqtt_callbacks = { 0 };

/* Broker last will of the MQTT consumer (see mqtt_app_set_will()).
 *
 * The strings are owned copies: the setter never stores a caller pointer, so
 * the consumer may free its own buffers immediately after registering.  The
 * `active` flag distinguishes "no will" from "a will with an empty payload",
 * which MQTT uses to delete a retained message.  Guarded by mqtt_will_lock;
 * the transport thread snapshots the description under that lock and hands the
 * borrowed snapshot to the backend for the duration of the connect. */
typedef struct {
	char topic[MQTT_APP_WILL_TOPIC_MAX_LEN + 1u];
	char payload[MQTT_APP_WILL_PAYLOAD_MAX_LEN + 1u];
	int qos;
	bool retain;
	bool active;
} mqtt_will_state_t;

static mqtt_will_state_t mqtt_will = { 0 };
/* Address-stable copy handed to the backend for the life of one session. */
static mqtt_will_state_t mqtt_will_snapshot = { 0 };
static osal_mutex_id_t mqtt_will_lock = NULL;
static volatile uint8_t mqtt_will_lock_state =
	0; /* 0=uninit,1=creating,2=ready */

/* Subscription registry.  Persistent entries are consumer ownership state:
 * they may be registered before mqtt_app_init() and are kept across
 * mqtt_app_deinit(), while non-persistent entries are scoped to a session and
 * cleared by deinit.  The lock is created lazily for the same reason, so
 * registration never depends on the transport lifecycle. */
static mqtt_subscription_t mqtt_subscriptions[MAX_SUBSCRIPTIONS];
static mqtt_pending_unsub_t mqtt_pending_unsubs[MAX_SUBSCRIPTIONS];
static osal_mutex_id_t mqtt_sub_lock = NULL;
static volatile uint8_t mqtt_sub_lock_state =
	0; /* 0=uninit,1=creating,2=ready */
/* Monotonic sequence counter (guarded by mqtt_sub_lock).  Every registration,
 * pending removal and externally ordered command takes the next value, so the
 * poll thread can interleave persistent intents and queued commands in call
 * order.  A subscription's value doubles as its generation for stale-
 * completion detection. */
static uint32_t mqtt_sub_generation;

static mqtt_connection_policy_t mqtt_policy = {
	.keepalive_sec = DEFAULT_KEEPALIVE_SEC,
	.reconnect_initial_delay_ms = DEFAULT_RECONNECT_INITIAL_DELAY_MS,
	.reconnect_max_delay_ms = DEFAULT_RECONNECT_MAX_DELAY_MS,
	.reconnect_exponential_backoff = false,
};

static void mqtt_backend_event_cb(const hq_mqtt_backend_event_t *event,
				  void *user);
static void mqtt_queue_cmd(mqtt_cmd_type_t type);

/* ---------- Observer registry (thread-safe registration) ------------------ */

/* Ensures the registry mutex exists.  Returns false when the mutex could not
 * be created; callers must refuse the registration in that case so access to
 * the registry never proceeds without synchronization. */
static uint8_t mqtt_registry_lock_state_load(void)
{
	/* An atomic read is required here too: readers may be the transport
	 * thread and can arrive before the first registration has completed. */
	return __sync_val_compare_and_swap(&mqtt_registry_lock_state, 0, 0);
}

static osal_mutex_id_t mqtt_registry_lock_load(void)
{
	/* Use an atomic pointer load so no reader observes a partially published
	 * identifier while the first user is publishing the mutex. */
	return __sync_val_compare_and_swap(&mqtt_registry_lock, NULL, NULL);
}

static bool mqtt_registry_lock_ensure(void)
{
	osal_mutex_id_t lock = NULL;
	uint8_t state;

	for (;;) {
		state = mqtt_registry_lock_state_load();
		if (state == 2)
			return mqtt_registry_lock_load() != NULL;

		/* Only the first caller creates the mutex; every other concurrent first
		 * user waits until the creator publishes a fully initialized lock. */
		if (state == 0 && __sync_bool_compare_and_swap(
					  &mqtt_registry_lock_state, 0, 1)) {
			if (osal_mutex_create(&lock, "mqtt_registry") !=
			    OSAL_SUCCESS) {
				/* Let another caller retry creation; no caller may use the
				 * callback slots while the state is not READY. */
				(void)__sync_lock_test_and_set(
					&mqtt_registry_lock_state, 0);
				return false;
			}

			/* Publish the pointer before READY with a full memory barrier. */
			(void)__sync_lock_test_and_set(&mqtt_registry_lock,
						       lock);
			(void)__sync_lock_test_and_set(
				&mqtt_registry_lock_state, 2);
			return true;
		}

		while (mqtt_registry_lock_state_load() == 1)
			(void)osal_task_delay_ms(1);
		/* The creator may have failed.  Loop so this caller either retries or
		 * observes a successfully published lock, rather than returning to a
		 * NULL-lock access path. */
	}
}

static bool mqtt_registry_lock_take(void)
{
	osal_mutex_id_t lock;

	if (!mqtt_registry_lock_ensure())
		return false;
	lock = mqtt_registry_lock_load();
	return lock != NULL && osal_mutex_take(lock) == OSAL_SUCCESS;
}

static void mqtt_registry_lock_give(void)
{
	osal_mutex_id_t lock = mqtt_registry_lock_load();

	if (lock != NULL)
		(void)osal_mutex_give(lock);
}

/* ---------- Will registration lock (same bootstrap as the registry) ------- */

static uint8_t mqtt_will_lock_state_load(void)
{
	return __sync_val_compare_and_swap(&mqtt_will_lock_state, 0, 0);
}

static osal_mutex_id_t mqtt_will_lock_load(void)
{
	return __sync_val_compare_and_swap(&mqtt_will_lock, NULL, NULL);
}

/* Creates the will mutex on first use.  The will may be registered before
 * mqtt_app_init(), so the lock cannot be created by the transport lifecycle;
 * on failure the caller refuses the registration instead of mutating the will
 * without synchronization. */
static bool mqtt_will_lock_ensure(void)
{
	osal_mutex_id_t lock = NULL;
	uint8_t state;

	for (;;) {
		state = mqtt_will_lock_state_load();
		if (state == 2)
			return mqtt_will_lock_load() != NULL;

		if (state == 0 &&
		    __sync_bool_compare_and_swap(&mqtt_will_lock_state, 0, 1)) {
			if (osal_mutex_create(&lock, "mqtt_will") !=
			    OSAL_SUCCESS) {
				(void)__sync_lock_test_and_set(
					&mqtt_will_lock_state, 0);
				return false;
			}
			(void)__sync_lock_test_and_set(&mqtt_will_lock, lock);
			(void)__sync_lock_test_and_set(&mqtt_will_lock_state,
						       2);
			return true;
		}

		while (mqtt_will_lock_state_load() == 1)
			(void)osal_task_delay_ms(1);
	}
}

static bool mqtt_will_lock_take(void)
{
	osal_mutex_id_t lock;

	if (!mqtt_will_lock_ensure())
		return false;
	lock = mqtt_will_lock_load();
	return lock != NULL && osal_mutex_take(lock) == OSAL_SUCCESS;
}

static void mqtt_will_lock_give(void)
{
	osal_mutex_id_t lock = mqtt_will_lock_load();

	if (lock != NULL)
		(void)osal_mutex_give(lock);
}

/* ---------- Subscription registry lock (same lazy bootstrap) -------------- */

static uint8_t mqtt_sub_lock_state_load(void)
{
	return __sync_val_compare_and_swap(&mqtt_sub_lock_state, 0, 0);
}

static osal_mutex_id_t mqtt_sub_lock_load(void)
{
	return __sync_val_compare_and_swap(&mqtt_sub_lock, NULL, NULL);
}

static bool mqtt_sub_lock_ensure(void)
{
	osal_mutex_id_t lock = NULL;
	uint8_t state;

	for (;;) {
		state = mqtt_sub_lock_state_load();
		if (state == 2)
			return mqtt_sub_lock_load() != NULL;

		if (state == 0 &&
		    __sync_bool_compare_and_swap(&mqtt_sub_lock_state, 0, 1)) {
			if (osal_mutex_create(&lock, "mqtt_subs") !=
			    OSAL_SUCCESS) {
				(void)__sync_lock_test_and_set(
					&mqtt_sub_lock_state, 0);
				return false;
			}
			(void)__sync_lock_test_and_set(&mqtt_sub_lock, lock);
			(void)__sync_lock_test_and_set(&mqtt_sub_lock_state,
						       2);
			return true;
		}

		while (mqtt_sub_lock_state_load() == 1)
			(void)osal_task_delay_ms(1);
	}
}

static bool mqtt_sub_lock_take(void)
{
	osal_mutex_id_t lock;

	if (!mqtt_sub_lock_ensure())
		return false;
	lock = mqtt_sub_lock_load();
	return lock != NULL && osal_mutex_take(lock) == OSAL_SUCCESS;
}

static void mqtt_sub_lock_give(void)
{
	osal_mutex_id_t lock = mqtt_sub_lock_load();

	if (lock != NULL)
		(void)osal_mutex_give(lock);
}

/* ---------- Observer fan-out (transport poll thread only) ----------------- */

/* Every *notify* helper snapshots both the safety and the client callback
 * sets under the registry lock and invokes them afterwards, outside the
 * lock.  The safety callbacks are always invoked first and IN ADDITION to
 * (never instead of) the product/client callbacks.  All callbacks run on
 * the transport poll thread (the caller of these helpers). */

static void mqtt_notify_connect(void)
{
	mqtt_connect_callback_t safety_cb = NULL;
	mqtt_connect_callback_t client_cb = NULL;

	if (mqtt_registry_lock_take()) {
		safety_cb = mqtt_safety_callbacks.connect_cb;
		client_cb = mqtt_callbacks.connect_cb;
		mqtt_registry_lock_give();
	}

	if (safety_cb)
		safety_cb();
	if (client_cb)
		client_cb();
}

static void mqtt_notify_disconnect(mqtt_disconnect_reason_t reason)
{
	mqtt_disconnect_callback_t safety_cb = NULL;
	mqtt_disconnect_callback_t client_cb = NULL;

	if (mqtt_registry_lock_take()) {
		safety_cb = mqtt_safety_callbacks.disconnect_cb;
		client_cb = mqtt_callbacks.disconnect_cb;
		mqtt_registry_lock_give();
	}

	if (safety_cb)
		safety_cb(reason);
	if (client_cb)
		client_cb(reason);
}

static void mqtt_notify_connect_failure(mqtt_connect_failure_reason_t reason)
{
	mqtt_connect_failure_callback_t safety_cb = NULL;
	mqtt_connect_failure_callback_t client_cb = NULL;

	if (mqtt_registry_lock_take()) {
		safety_cb = mqtt_safety_callbacks.connect_failure_cb;
		client_cb = mqtt_callbacks.connect_failure_cb;
		mqtt_registry_lock_give();
	}

	if (safety_cb)
		safety_cb(reason);
	if (client_cb)
		client_cb(reason);
}

/* ---------- Configuration-owner validation gate --------------------------- */

/* Owned, immutable copy of every transport configuration value the
 * apply-config handler (and only it) uses for its reconnect.  This is the
 * single source of truth for both the validation step and the subsequent
 * connect: mqtt_connect() never rereads the mutable mqtt_config
 * globals for a gated reconnect, so a concurrent public setter cannot change
 * the address, SSL mode, skip-verify flag or certificate material between
 * the gate's approval and the transport actually using it.  The string
 * fields are owned copies, not pointers into the mutable configuration. */
typedef struct {
	char address[MQTT_CONFIG_STR_SIZE];
	char username[MQTT_CONFIG_STR_SIZE];
	char password[MQTT_CONFIG_STR_SIZE];
	char client_id[MQTT_CONFIG_STR_SIZE];
	bool ssl_enabled;
	bool skip_verify;
	mqtt_cert_source_t cert_source;
	char cert_value[MQTT_CONFIG_STR_SIZE]; /* source value (path or raw) */
	char cert_resolved[MQTT_CERT_MAX_SIZE]; /* PEM handed to the TLS stack */
	mqtt_cert_source_t client_cert_source;
	char client_cert_value[MQTT_CONFIG_STR_SIZE];
	char client_cert_resolved[MQTT_CERT_MAX_SIZE];
	mqtt_cert_source_t client_key_source;
	char client_key_value[MQTT_CONFIG_STR_SIZE];
	char client_key_resolved[MQTT_CERT_MAX_SIZE];
} mqtt_candidate_t;

/* The candidate approved by the gate for the in-flight apply-config
 * reconnect.  Candidate contents are owned by the transport poll thread;
 * the validity bit is also invalidated by the application thread when
 * deinitialization begins.  It is meaningful only between
 * MQTT_CMD_TYPE_APPLY_CONFIG acceptance and connect completion. */
static mqtt_candidate_t mqtt_pending_candidate;
/* Accessed by the application thread during deinit and by the transport
 * thread during connect setup.  Keep the validity bit atomic: the candidate
 * remains allocated for the whole module lifetime, but its approval is valid
 * only for the current in-flight apply-config operation. */
static volatile uint8_t mqtt_pending_candidate_valid;

static bool mqtt_pending_candidate_is_valid(void)
{
	return __sync_val_compare_and_swap(&mqtt_pending_candidate_valid, 0,
					   0) != 0;
}

static void mqtt_set_pending_candidate_valid(bool valid)
{
	(void)__sync_lock_test_and_set(&mqtt_pending_candidate_valid,
				       valid ? 1u : 0u);
}

static void mqtt_copy_str(char *dst, size_t dst_size, const char *src)
{
	strncpy(dst, src ? src : "", dst_size - 1);
	dst[dst_size - 1] = '\0';
}

static void mqtt_capture_candidate(mqtt_candidate_t *cand)
{
	mqtt_cert_source_t source = MQTT_CERT_SOURCE_NONE;
	const char *value = NULL;
	const char *resolved = NULL;
	bool flag = false;

	memset(cand, 0, sizeof(*cand));

	mqtt_copy_str(cand->address, sizeof(cand->address),
		      mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS));
	mqtt_copy_str(cand->username, sizeof(cand->username),
		      mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	mqtt_copy_str(cand->password, sizeof(cand->password),
		      mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
	mqtt_copy_str(cand->client_id, sizeof(cand->client_id),
		      mqtt_config_get_string(MQTT_CONFIG_VALUE_CLIENT_ID));

	(void)mqtt_config_get_bool(&flag, MQTT_CONFIG_VALUE_SSL);
	cand->ssl_enabled = flag;
	(void)mqtt_config_get_bool(&flag, MQTT_CONFIG_VALUE_SKIP_VERIFY);
	cand->skip_verify = flag;

	(void)mqtt_config_get_cert_source(&source, &value,
					  MQTT_CONFIG_VALUE_CERT);
	cand->cert_source = source;
	mqtt_copy_str(cand->cert_value, sizeof(cand->cert_value), value);
	resolved = mqtt_config_get_cert(MQTT_CONFIG_VALUE_CERT);
	mqtt_copy_str(cand->cert_resolved, sizeof(cand->cert_resolved),
		      resolved);

	(void)mqtt_config_get_cert_source(&source, &value,
					  MQTT_CONFIG_VALUE_CLIENT_CERT);
	cand->client_cert_source = source;
	mqtt_copy_str(cand->client_cert_value, sizeof(cand->client_cert_value),
		      value);
	resolved = mqtt_config_get_cert(MQTT_CONFIG_VALUE_CLIENT_CERT);
	mqtt_copy_str(cand->client_cert_resolved,
		      sizeof(cand->client_cert_resolved), resolved);

	(void)mqtt_config_get_cert_source(&source, &value,
					  MQTT_CONFIG_VALUE_CLIENT_KEY);
	cand->client_key_source = source;
	mqtt_copy_str(cand->client_key_value, sizeof(cand->client_key_value),
		      value);
	resolved = mqtt_config_get_cert(MQTT_CONFIG_VALUE_CLIENT_KEY);
	mqtt_copy_str(cand->client_key_resolved,
		      sizeof(cand->client_key_resolved), resolved);
}

/* Builds the public, read-only snapshot view handed to the registered
 * validation callback.  All pointers reference the owned candidate buffers,
 * which stay valid for the whole apply-config decision. */
static void mqtt_snapshot_from_candidate(mqtt_config_snapshot_t *snapshot,
					 const mqtt_candidate_t *cand)
{
	memset(snapshot, 0, sizeof(*snapshot));
	snapshot->address = cand->address;
	snapshot->client_id = cand->client_id;
	snapshot->ssl_enabled = cand->ssl_enabled;
	snapshot->skip_verify = cand->skip_verify;
	snapshot->cert_source = cand->cert_source;
	snapshot->cert_value = cand->cert_value;
	snapshot->cert_resolved = cand->cert_resolved;
	snapshot->client_cert_source = cand->client_cert_source;
	snapshot->client_cert_value = cand->client_cert_value;
	snapshot->client_cert_resolved = cand->client_cert_resolved;
	snapshot->client_key_source = cand->client_key_source;
	snapshot->client_key_value = cand->client_key_value;
	snapshot->client_key_resolved = cand->client_key_resolved;
}

/* Returns true when the apply-config handler may reconnect.  The gate is
 * fail-closed: only a registered configuration-owner callback that returns
 * true can lift it.  With no designated owner registered the update is
 * refused, so an unvalidated mutated configuration can never reach the
 * transport through the generic mqtt_config_save() path.  Runs on the
 * transport poll thread. */
static bool mqtt_config_gate_accepts(mqtt_config_snapshot_t *snapshot)
{
	mqtt_config_validation_callback_t validator = NULL;
	bool accepted = false;

	if (mqtt_registry_lock_take()) {
		validator = mqtt_config_validator;
		mqtt_registry_lock_give();
	}

	if (validator != NULL)
		accepted = validator(snapshot);

	return accepted;
}

static void mqtt_queue_cmd_wakeup(mqtt_cmd_type_t type);
static void mqtt_reset_runtime_timers(void);
static void apply_connection_policy(const mqtt_connection_policy_t *policy);
static bool create_timers(void);
static void destroy_timers(void);
static bool create_sync_objects(void);
static void destroy_sync_objects(void);

static uint16_t clamp_keepalive_sec(uint16_t value)
{
	if (value == 0)
		return DEFAULT_KEEPALIVE_SEC;
	if (value < MIN_KEEPALIVE_SEC)
		return MIN_KEEPALIVE_SEC;
	if (value > MAX_KEEPALIVE_SEC)
		return MAX_KEEPALIVE_SEC;
	return value;
}

static uint32_t clamp_reconnect_delay_ms(uint32_t value, uint32_t fallback)
{
	if (value == 0)
		return fallback;
	if (value < MIN_RECONNECT_DELAY_MS)
		return MIN_RECONNECT_DELAY_MS;
	if (value > MAX_RECONNECT_DELAY_MS)
		return MAX_RECONNECT_DELAY_MS;
	return value;
}

static uint32_t compute_ping_interval_ms(uint16_t keepalive_sec)
{
	uint32_t interval = ((uint32_t)keepalive_sec * 1000U) / 2U;

	if (interval < MIN_PING_INTERVAL_MS)
		interval = MIN_PING_INTERVAL_MS;

	return interval;
}

static uint32_t compute_reconnect_delay_ms(void)
{
	uint32_t delay = mqtt_state.reconnect_initial_delay_ms;

	if (!mqtt_state.reconnect_exponential_backoff) {
		return delay;
	}

	for (uint32_t i = 0; i < mqtt_state.reconnect_attempt &&
			     delay < mqtt_state.reconnect_max_delay_ms;
	     i++) {
		if (delay > mqtt_state.reconnect_max_delay_ms / 2U) {
			delay = mqtt_state.reconnect_max_delay_ms;
			break;
		}
		delay *= 2U;
	}

	if (delay > mqtt_state.reconnect_max_delay_ms)
		delay = mqtt_state.reconnect_max_delay_ms;

	return delay;
}

/* ---------- Subscription helpers (transport poll thread only) ------------- */

static mqtt_subscription_t *find_subscription(const char *topic)
{
	if (!topic)
		return NULL;

	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (mqtt_subscriptions[i].active &&
		    strcmp(mqtt_subscriptions[i].topic, topic) == 0)
			return &mqtt_subscriptions[i];
	}
	return NULL;
}

static mqtt_subscription_t *find_free_subscription_slot(void)
{
	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (!mqtt_subscriptions[i].active)
			return &mqtt_subscriptions[i];
	}
	return NULL;
}

static void clear_subscription(mqtt_subscription_t *sub)
{
	if (sub) {
		memset(sub->topic, 0, sizeof(sub->topic));
		sub->qos = 0;
		sub->callback = NULL;
		sub->active = false;
		sub->persistent = false;
		sub->needs_subscribe = false;
		sub->ack_state = MQTT_SUBSCRIPTION_NONE;
		sub->packet_id = 0;
		sub->generation = 0;
	}
}

static void remove_pending_unsub_locked(const char *topic)
{
	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (mqtt_pending_unsubs[i].active &&
		    strcmp(mqtt_pending_unsubs[i].topic, topic) == 0) {
			memset(mqtt_pending_unsubs[i].topic, 0,
			       sizeof(mqtt_pending_unsubs[i].topic));
			mqtt_pending_unsubs[i].active = false;
		}
	}
}

static bool add_pending_unsub_locked(const char *topic, uint32_t order)
{
	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (mqtt_pending_unsubs[i].active &&
		    strcmp(mqtt_pending_unsubs[i].topic, topic) == 0)
			return true;
	}

	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (!mqtt_pending_unsubs[i].active) {
			strncpy(mqtt_pending_unsubs[i].topic, topic,
				sizeof(mqtt_pending_unsubs[i].topic) - 1);
			mqtt_pending_unsubs[i]
				.topic[sizeof(mqtt_pending_unsubs[i].topic) - 1] =
				'\0';
			mqtt_pending_unsubs[i].order = order;
			mqtt_pending_unsubs[i].active = true;
			return true;
		}
	}
	return false;
}

static void clear_pending_unsubs_locked(void)
{
	memset(mqtt_pending_unsubs, 0, sizeof(mqtt_pending_unsubs));
}

static void discard_pending_unsubs(void)
{
	if (!mqtt_sub_lock_take())
		return;
	clear_pending_unsubs_locked();
	mqtt_sub_lock_give();
}

static void clear_nonpersistent_subscriptions(void)
{
	if (!mqtt_sub_lock_take())
		return;

	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (mqtt_subscriptions[i].active &&
		    !mqtt_subscriptions[i].persistent)
			clear_subscription(&mqtt_subscriptions[i]);
	}

	mqtt_sub_lock_give();
}

/* Sends the subscription changes made by the persistent API.  The API itself
 * only records consumer intent and wakes the poll thread, so a full command
 * queue can never drop the request: every drain retries the remaining dirty
 * entries until the backend has taken them.
 *
 * Only intents up to `max_order` are sent.  The drain passes the order of the
 * command it is about to dispatch, so an intent recorded after that command
 * (e.g. a re-registration after an UNSUBSCRIBE was queued) is not sent ahead
 * of it; the trailing sync after the queue is empty sends the rest.
 *
 * Dirty state is cleared only AFTER the backend accepted the packet, and only
 * while the registration generation still matches the snapshot: a registration
 * that a consumer re-issued while the packet was in flight stays dirty and is
 * re-sent on the next wakeup.  A failed send leaves the state dirty as well;
 * the backend reports an OOM abort by closing the connection, so the reconnect
 * resync retries it. */
static void sync_persistent_subscriptions(uint32_t max_order)
{
	char topic[MQTT_APP_TOPIC_MAX_LEN];
	uint32_t order;
	int qos;
	uint32_t generation;
	int i;

	if (!mqtt_state.session || !mqtt_state.connected)
		return;

	/* Each intent is copied out under the lock one entry at a time, so the
	 * poll task stack never scales with MAX_SUBSCRIPTIONS.  Removals go
	 * first, so a topic removed and immediately re-registered ends up
	 * subscribed on the broker. */
	for (i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		uint16_t packet_id = 0;

		if (!mqtt_sub_lock_take())
			return;

		if (!mqtt_pending_unsubs[i].active ||
		    mqtt_pending_unsubs[i].order > max_order) {
			mqtt_sub_lock_give();
			continue;
		}

		strncpy(topic, mqtt_pending_unsubs[i].topic,
			sizeof(topic) - 1);
		topic[sizeof(topic) - 1] = '\0';
		order = mqtt_pending_unsubs[i].order;
		memset(mqtt_pending_unsubs[i].topic, 0,
		       sizeof(mqtt_pending_unsubs[i].topic));
		mqtt_pending_unsubs[i].active = false;

		mqtt_sub_lock_give();

		if (hq_mqtt_backend_unsubscribe(mqtt_state.session, topic,
						&packet_id) &&
		    packet_id != 0)
			continue;

		/* Keep the removal pending unless the consumer re-registered
		 * the topic (the new SUBSCRIBE replaces the broker state) or
		 * re-removed it (a newer pending entry already exists, and
		 * add_pending_unsub_locked() is idempotent) while this packet
		 * was in flight. */
		if (mqtt_sub_lock_take()) {
			if (!find_subscription(topic))
				(void)add_pending_unsub_locked(topic, order);
			mqtt_sub_lock_give();
		}
	}

	for (i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		uint16_t packet_id = 0;

		if (!mqtt_sub_lock_take())
			return;

		if (!mqtt_subscriptions[i].active ||
		    !mqtt_subscriptions[i].needs_subscribe ||
		    mqtt_subscriptions[i].generation > max_order) {
			mqtt_sub_lock_give();
			continue;
		}

		strncpy(topic, mqtt_subscriptions[i].topic,
			sizeof(topic) - 1);
		topic[sizeof(topic) - 1] = '\0';
		qos = mqtt_subscriptions[i].qos;
		generation = mqtt_subscriptions[i].generation;

		mqtt_sub_lock_give();

		if (!hq_mqtt_backend_subscribe(mqtt_state.session, topic, qos,
					       &packet_id) ||
		    packet_id == 0)
			continue; /* stays dirty, retried on next wakeup */

		if (mqtt_sub_lock_take()) {
			mqtt_subscription_t *entry = find_subscription(topic);
			if (entry && entry->generation == generation) {
				entry->needs_subscribe = false;
				entry->packet_id = packet_id;
			}
			mqtt_sub_lock_give();
		}
	}
}

/* A new connection has no subscriptions: every registered entry becomes dirty
 * and is sent by sync_persistent_subscriptions(), which keeps it dirty until the
 * backend has taken the SUBSCRIBE.  A refused entry is retried too and stays
 * refused until the broker grants it. */
static void resubscribe_all(void)
{
	if (!mqtt_state.session)
		return;

	if (!mqtt_sub_lock_take())
		return;
	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		if (mqtt_subscriptions[i].active)
			mqtt_subscriptions[i].needs_subscribe = true;
	}
	mqtt_sub_lock_give();

	sync_persistent_subscriptions(UINT32_MAX);
}

/* The session ended: its grants are gone and no SUBACK is coming anymore. */
static void forget_subscription_acks(void)
{
	if (!mqtt_sub_lock_take())
		return;
	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		mqtt_subscriptions[i].packet_id = 0;
		if (mqtt_subscriptions[i].ack_state == MQTT_SUBSCRIPTION_ACTIVE)
			mqtt_subscriptions[i].ack_state =
				MQTT_SUBSCRIPTION_PENDING;
	}
	mqtt_sub_lock_give();
}

/* Records the broker's answer on the entry whose SUBSCRIBE it acknowledges. */
static void note_suback(uint16_t packet_id, uint8_t code)
{
	if (packet_id == 0 || !mqtt_sub_lock_take())
		return;
	for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
		mqtt_subscription_t *sub = &mqtt_subscriptions[i];

		if (!sub->active || sub->packet_id != packet_id)
			continue;
		sub->packet_id = 0;
		if (code >= 0x80u) {
			sub->ack_state = MQTT_SUBSCRIPTION_REFUSED;
			osal_log_warning(
				"MQTT subscription refused topic=%s code=%u",
				sub->topic, (unsigned)code);
		} else {
			sub->ack_state = MQTT_SUBSCRIPTION_ACTIVE;
		}
		break;
	}
	mqtt_sub_lock_give();
}

/* ---------- Timer callbacks (queue + wakeup only) ------------------------- */

static void reconnect_timer_cb(osal_timer_id_t timer_id)
{
	(void)timer_id;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_CONNECT);
}

static void ping_timer_cb(osal_timer_id_t timer_id)
{
	(void)timer_id;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_PING);
}

static void puback_timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_PUBACK_TIMEOUT);
}

static void suback_timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_SUBACK_TIMEOUT);
}

static void unsuback_timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_UNSUBACK_TIMEOUT);
}

/* ---------- Tracked publications ------------------------------------------ */

static mqtt_tracked_publish_t *find_tracked(mqtt_publish_ticket_t ticket)
{
	for (int i = 0; i < MQTT_APP_TRACKED_PUBLISHES_MAX; i++) {
		if (mqtt_tracked[i].ticket == ticket)
			return &mqtt_tracked[i];
	}
	return NULL;
}

/* A free entry, else the oldest finished one; NULL while all are pending.
 * The caller holds mqtt_sub_lock. */
static mqtt_tracked_publish_t *tracked_room(void)
{
	mqtt_tracked_publish_t *room = find_tracked(0);

	if (room != NULL)
		return room;
	for (int i = 0; i < MQTT_APP_TRACKED_PUBLISHES_MAX; i++) {
		mqtt_tracked_publish_t *entry = &mqtt_tracked[i];

		if (entry->state != MQTT_PUBLISH_PENDING &&
		    (room == NULL || entry->ticket < room->ticket))
			room = entry;
	}
	return room;
}

static void note_publish_sent(mqtt_publish_ticket_t ticket, bool sent,
			      uint16_t packet_id)
{
	mqtt_tracked_publish_t *entry;

	if (ticket == 0 || !mqtt_sub_lock_take())
		return;
	entry = find_tracked(ticket);
	if (entry != NULL) {
		entry->packet_id = packet_id;
		entry->state = sent ? MQTT_PUBLISH_PENDING : MQTT_PUBLISH_LOST;
	}
	mqtt_sub_lock_give();
}

static void note_puback(uint16_t packet_id)
{
	if (packet_id == 0 || !mqtt_sub_lock_take())
		return;
	for (int i = 0; i < MQTT_APP_TRACKED_PUBLISHES_MAX; i++) {
		mqtt_tracked_publish_t *entry = &mqtt_tracked[i];

		if (entry->ticket != 0 && entry->packet_id == packet_id &&
		    entry->state == MQTT_PUBLISH_PENDING)
			entry->state = MQTT_PUBLISH_DELIVERED;
	}
	mqtt_sub_lock_give();
}

/* The session ended: nothing unacknowledged is known to have arrived. */
static void lose_pending_publishes(void)
{
	if (!mqtt_sub_lock_take())
		return;
	for (int i = 0; i < MQTT_APP_TRACKED_PUBLISHES_MAX; i++) {
		if (mqtt_tracked[i].state == MQTT_PUBLISH_PENDING) {
			mqtt_tracked[i].packet_id = 0;
			mqtt_tracked[i].state = MQTT_PUBLISH_LOST;
		}
	}
	mqtt_sub_lock_give();
}

/* ---------- Queue and wakeup helpers -------------------------------------- */

static void mqtt_queue_cmd(mqtt_cmd_type_t type)
{
	mqtt_cmd_t cmd = { 0 };
	cmd.type = type;
	(void)osal_queue_send(mqtt_sync.cmd_queue, &cmd, 0);
}

static void mqtt_queue_cmd_wakeup(mqtt_cmd_type_t type)
{
	mqtt_queue_cmd(type);
	hq_mqtt_backend_wakeup();
}

/* ---------- Transport-thread MQTT actions --------------------------------- */

static void schedule_reconnect(void)
{
	uint32_t delay_ms = compute_reconnect_delay_ms();

	(void)osal_timer_stop(mqtt_timers.reconnect, 0);
	(void)osal_timer_change_period(mqtt_timers.reconnect, delay_ms, 0);
	(void)osal_timer_start(mqtt_timers.reconnect, 0);

	if (mqtt_state.reconnect_attempt < 31U)
		mqtt_state.reconnect_attempt++;
}

/* Snapshots the registered will into the backend connect options.
 *
 * The snapshot has static storage: the backend keeps the borrowed will
 * pointers in the session it creates (private/mqtt_backend.h requires them to
 * stay valid until the session closes), so a stack copy would dangle.  Only
 * one connect runs at a time - it is issued from the transport poll thread -
 * so a single snapshot cannot be clobbered while a session uses it.
 *
 * No will leaves the will fields NULL, which a backend turns into a CONNECT
 * without the will flag.  The will is deliberately NOT part of the gated
 * candidate: it is a session property of the MQTT consumer, not broker
 * configuration, so mqtt_config_snapshot_t keeps comparing exactly what it
 * compares today. */
static void mqtt_apply_will_opts(hq_mqtt_backend_connect_opts_t *opts)
{
	opts->will_topic = NULL;
	opts->will_payload = NULL;
	opts->will_qos = 0;
	opts->will_retain = false;

	if (!mqtt_will_lock_take())
		return;

	if (mqtt_will.active) {
		mqtt_will_snapshot = mqtt_will;
		opts->will_topic = mqtt_will_snapshot.topic;
		opts->will_payload = mqtt_will_snapshot.payload;
		opts->will_qos = mqtt_will_snapshot.qos;
		opts->will_retain = mqtt_will_snapshot.retain;
	}

	mqtt_will_lock_give();
}

static void mqtt_connect(void)
{
	const char *address, *username, *password, *client_id;
	const char *tls_ca, *tls_cert, *tls_key;
	hq_mqtt_backend_connect_opts_t opts;
	bool skip_verify = false;
	bool use_cand = mqtt_pending_candidate_is_valid();

	if (use_cand) {
		/* A gated apply-config reconnect must use ONLY the validated
		 * candidate; never reread the mutable global configuration. */
		address = mqtt_pending_candidate.address;
		username = mqtt_pending_candidate.username;
		password = mqtt_pending_candidate.password;
		client_id = mqtt_pending_candidate.client_id;
		skip_verify = mqtt_pending_candidate.skip_verify;
		tls_ca = mqtt_pending_candidate.cert_resolved;
		tls_cert = mqtt_pending_candidate.client_cert_resolved;
		tls_key = mqtt_pending_candidate.client_key_resolved;
	} else {
		address = mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS);
		username = mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME);
		password = mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD);
		client_id = mqtt_config_get_string(MQTT_CONFIG_VALUE_CLIENT_ID);
		(void)mqtt_config_get_bool(&skip_verify,
					   MQTT_CONFIG_VALUE_SKIP_VERIFY);
		tls_ca = mqtt_config_get_cert(MQTT_CONFIG_VALUE_CERT);
		tls_cert = mqtt_config_get_cert(MQTT_CONFIG_VALUE_CLIENT_CERT);
		tls_key = mqtt_config_get_cert(MQTT_CONFIG_VALUE_CLIENT_KEY);
	}

	if (!address || address[0] == '\0') {
		osal_log_error("MQTT address is empty: provide mqtt.json or set CONFIG_MQTT_DEFAULT_ADDRESS");
		return;
	}

	if (mqtt_state.session != NULL) {
		hq_mqtt_backend_abort(mqtt_state.session);
		mqtt_state.session = NULL;
	}

	memset(&opts, 0, sizeof(opts));
	opts.address = address;
	opts.client_id = client_id && client_id[0] ? client_id : "hq_";
	opts.username = username ? username : "";
	opts.password = password ? password : "";
	opts.keepalive_sec = mqtt_state.keepalive_sec;
	opts.clean_session = true;
	opts.tls_skip_verify = skip_verify;
	opts.tls_ca_pem = tls_ca;
	opts.tls_client_cert_pem = tls_cert;
	opts.tls_client_key_pem = tls_key;
	mqtt_apply_will_opts(&opts);

	osal_log_info("MQTT connecting address=%s client_id=%s", address,
		      opts.client_id);

	mqtt_state.session = hq_mqtt_backend_connect(&opts);
	if (!mqtt_state.session) {
		osal_log_error("MQTT connection creation failed");
		mqtt_notify_connect_failure(
			MQTT_CONNECT_FAILURE_REASON_CONNECT_CREATE_FAILED);
		schedule_reconnect();
		return;
	}
}

static void mqtt_connected(void)
{
	if (!mqtt_state.initialized)
		return;

	mqtt_state.connected = true;
	mqtt_state.reconnect_enabled = true;
	mqtt_state.reconnect_attempt = 0;
	(void)osal_timer_stop(mqtt_timers.reconnect, 0);

	/* The gated apply-config candidate has served its purpose (TLS was set
	 * up on MG_EV_CONNECT); any later reconnect uses the regular path. */
	mqtt_set_pending_candidate_valid(false);

	osal_log_info("MQTT connected");
	resubscribe_all();

	(void)osal_timer_stop(mqtt_timers.ping, 0);
	(void)osal_timer_change_period(
		mqtt_timers.ping,
		compute_ping_interval_ms(mqtt_state.keepalive_sec), 0);
	(void)osal_timer_start(mqtt_timers.ping, 0);

	mqtt_notify_connect();
	sync_persistent_subscriptions(UINT32_MAX);
}

static void mqtt_disconnected(mqtt_disconnect_reason_t reason)
{
	bool was_connected = mqtt_state.connected;

	mqtt_state.connected = false;
	mqtt_state.session = NULL;
	mqtt_acks.suback_pending = false;
	mqtt_acks.suback_packet_id = 0;
	mqtt_acks.unsuback_pending = false;
	mqtt_acks.unsuback_packet_id = 0;
	discard_pending_unsubs();
	forget_subscription_acks();
	lose_pending_publishes();
	osal_log_warning("MQTT disconnected");

	(void)osal_timer_stop(mqtt_timers.reconnect, 0);
	(void)osal_timer_stop(mqtt_timers.ping, 0);

	if (was_connected)
		mqtt_notify_disconnect(reason);

	if (!was_connected && reason == MQTT_DISCONNECT_REASON_ERROR)
		mqtt_notify_connect_failure(
			MQTT_CONNECT_FAILURE_REASON_TRANSPORT_ERROR);

	if (mqtt_state.reconnect_enabled)
		schedule_reconnect();
}

static void mqtt_reset_runtime_timers(void)
{
	(void)osal_timer_stop(mqtt_timers.puback, 0);
	(void)osal_timer_stop(mqtt_timers.suback, 0);
	(void)osal_timer_stop(mqtt_timers.unsuback, 0);
	(void)osal_timer_stop(mqtt_timers.reconnect, 0);
	(void)osal_timer_stop(mqtt_timers.ping, 0);
}

static void mqtt_disconnect_internal(bool preserve_pending_candidate)
{
	bool was_connected = mqtt_state.connected;

	/* An explicit stop/rejection invalidates any approved candidate.  The only
	 * caller allowed to preserve it is the approved apply-config path, which
	 * immediately starts the disconnect-and-retry sequence. */
	if (!preserve_pending_candidate)
		mqtt_set_pending_candidate_valid(false);

	mqtt_state.reconnect_enabled = false;
	mqtt_state.reconnect_attempt = 0;
	mqtt_reset_runtime_timers();

	if (mqtt_state.session != NULL) {
		hq_mqtt_backend_disconnect(mqtt_state.session);
		/* The backend only buffers the DISCONNECT: the transport flushes it
		 * and closes the session on a later poll iteration.  Whoever stops
		 * the transport must wait for that close, otherwise the packet is
		 * dropped and the broker publishes the will of a clean shutdown (see
		 * handle_cmd_shutdown()). */
		mqtt_state.session = NULL;
	}

	mqtt_state.connected = false;
	mqtt_acks.suback_pending = false;
	mqtt_acks.suback_packet_id = 0;
	mqtt_acks.unsuback_pending = false;
	mqtt_acks.unsuback_packet_id = 0;
	discard_pending_unsubs();
	forget_subscription_acks();
	lose_pending_publishes();

	if (was_connected)
		mqtt_notify_disconnect(MQTT_DISCONNECT_REASON_EXPLICIT);
}

/* ---------- Command handlers (transport poll thread) ---------------------- */

static void handle_cmd_connect(void)
{
	if (mqtt_state.initialized && !mqtt_state.connected) {
		/* CONNECT is also the retry path for an approved apply-config
		 * operation.  Preserve its candidate until that operation succeeds;
		 * otherwise a setter that runs after approval could make an automatic
		 * retry reconnect with unvalidated values.  Initial/plain connects have
		 * no candidate and continue to use the current configuration. */
		mqtt_state.reconnect_enabled = true;
		mqtt_connect();
	}
}

static void handle_cmd_disconnect(void)
{
	mqtt_disconnect_internal(false);
}

static void handle_cmd_apply_config(void)
{
	mqtt_config_snapshot_t snapshot;

	/* The generic apply-config path must never reconnect from an
	 * unvalidated mutated configuration.  Capture an OWNED candidate with
	 * the exact values the reconnect would use and let the designated
	 * configuration owner validate it BEFORE the transport is touched.
	 * The gate is fail-closed: without a registered owner the update is
	 * refused.  On rejection the reconnect is skipped, the failure
	 * observer is notified and the transport is left disconnected (no
	 * automatic retry). */
	mqtt_capture_candidate(&mqtt_pending_candidate);
	mqtt_snapshot_from_candidate(&snapshot, &mqtt_pending_candidate);

	if (!mqtt_config_gate_accepts(&snapshot)) {
		mqtt_set_pending_candidate_valid(false);
		osal_log_error(
			"MQTT apply-config rejected by configuration owner");
		mqtt_disconnect_internal(false);
		mqtt_state.reconnect_enabled = false;
		mqtt_notify_connect_failure(
			MQTT_CONNECT_FAILURE_REASON_CONFIG_REJECTED);
		return;
	}

	/* Approved: the reconnect below (including the TLS parameters it hands to
	 * the transport backend) reads only mqtt_pending_candidate, never the
	 * mutable global configuration, so a concurrent setter cannot swap in
	 * values the owner did not approve. */
	mqtt_set_pending_candidate_valid(true);
	mqtt_disconnect_internal(true);
	mqtt_state.reconnect_enabled = true;
	mqtt_connect();
}

static void handle_cmd_publish(const mqtt_cmd_t *cmd)
{
	uint16_t packet_id = 0;

	if (!mqtt_state.session || !mqtt_state.connected) {
		osal_log_warning("MQTT publish skipped: disconnected");
		note_publish_sent(cmd->order, false, 0);
		return;
	}

	mqtt_acks.puback_received = false;

	strncpy(mqtt_state.publish_topic, cmd->topic,
		sizeof(mqtt_state.publish_topic) - 1);
	mqtt_state.publish_topic[sizeof(mqtt_state.publish_topic) - 1] = '\0';
	strncpy(mqtt_state.publish_message, cmd->message,
		sizeof(mqtt_state.publish_message) - 1);
	mqtt_state.publish_message[sizeof(mqtt_state.publish_message) - 1] =
		'\0';

	mqtt_state.retries = 0;

	bool sent = hq_mqtt_backend_publish(mqtt_state.session,
					    mqtt_state.publish_topic,
					    mqtt_state.publish_message,
					    cmd->qos, cmd->retain, &packet_id);

	note_publish_sent(cmd->order, sent, packet_id);

	if (cmd->qos == 1)
		(void)osal_timer_start(mqtt_timers.puback, 0);
}

static void handle_cmd_subscribe(const mqtt_cmd_t *cmd)
{
	uint16_t packet_id = 0;

	if (!mqtt_state.session || !mqtt_state.connected) {
		osal_log_warning("MQTT subscribe skipped: disconnected");
		mqtt_acks.suback_pending = false;
		mqtt_acks.suback_packet_id = 0;
		(void)osal_bin_sem_give(mqtt_sync.suback);
		return;
	}

	strncpy(mqtt_state.pending_subscribe_topic, cmd->topic,
		sizeof(mqtt_state.pending_subscribe_topic) - 1);
	mqtt_state.pending_subscribe_topic
		[sizeof(mqtt_state.pending_subscribe_topic) - 1] = '\0';

	mqtt_acks.suback_received = false;
	mqtt_acks.suback_pending = false;
	mqtt_acks.suback_packet_id = 0;

	if (!hq_mqtt_backend_subscribe(mqtt_state.session, cmd->topic,
				       cmd->qos, &packet_id) ||
	    packet_id == 0) {
		osal_log_warning("MQTT subscribe send failed topic=%s",
				 cmd->topic);
		(void)osal_bin_sem_give(mqtt_sync.suback);
		return;
	}

	mqtt_acks.suback_packet_id = packet_id;
	mqtt_acks.suback_pending = true;

	if (mqtt_sub_lock_take()) {
		mqtt_subscription_t *entry = find_subscription(cmd->topic);

		/* An entry registered again meanwhile is sent once more. */
		if (entry && !entry->needs_subscribe)
			entry->packet_id = packet_id;
		mqtt_sub_lock_give();
	}
}

static void handle_cmd_unsubscribe(const mqtt_cmd_t *cmd)
{
	uint16_t packet_id = 0;

	if (!mqtt_state.session || !mqtt_state.connected) {
		osal_log_warning("MQTT unsubscribe skipped: disconnected");
		mqtt_acks.unsuback_pending = false;
		mqtt_acks.unsuback_packet_id = 0;
		(void)osal_bin_sem_give(mqtt_sync.unsuback);
		return;
	}

	strncpy(mqtt_state.pending_unsubscribe_topic, cmd->topic,
		sizeof(mqtt_state.pending_unsubscribe_topic) - 1);
	mqtt_state.pending_unsubscribe_topic
		[sizeof(mqtt_state.pending_unsubscribe_topic) - 1] = '\0';

	mqtt_acks.unsuback_received = false;
	mqtt_acks.unsuback_pending = false;
	mqtt_acks.unsuback_packet_id = 0;

	if (!hq_mqtt_backend_unsubscribe(mqtt_state.session, cmd->topic,
					 &packet_id) ||
	    packet_id == 0) {
		osal_log_warning("MQTT unsubscribe send failed topic=%s",
				 cmd->topic);
		(void)osal_bin_sem_give(mqtt_sync.unsuback);
		return;
	}

	mqtt_acks.unsuback_packet_id = packet_id;
	mqtt_acks.unsuback_pending = true;
}

static void handle_cmd_ping(void)
{
	if (mqtt_state.connected && mqtt_state.session != NULL)
		(void)hq_mqtt_backend_ping(mqtt_state.session);
}

static void handle_cmd_puback_timeout(void)
{
	if (mqtt_acks.puback_received)
		return;

	if (mqtt_state.retries < RETRY_COUNT && mqtt_state.session) {
		osal_log_warning("MQTT PUBACK timeout, retries disabled");
		mqtt_state.retries = RETRY_COUNT;
		return;
	}

	osal_log_error("MQTT PUBACK retry limit reached");
	(void)osal_bin_sem_give(mqtt_sync.puback);
	(void)osal_timer_stop(mqtt_timers.puback, 0);
}

static void handle_cmd_suback_timeout(void)
{
	if (!mqtt_acks.suback_pending || mqtt_acks.suback_received)
		return;
	mqtt_acks.suback_pending = false;
	mqtt_acks.suback_packet_id = 0;
	osal_log_warning("MQTT SUBACK timeout topic=%s",
			 mqtt_state.pending_subscribe_topic);
	(void)osal_bin_sem_give(mqtt_sync.suback);
}

static void handle_cmd_unsuback_timeout(void)
{
	if (!mqtt_acks.unsuback_pending || mqtt_acks.unsuback_received)
		return;
	mqtt_acks.unsuback_pending = false;
	mqtt_acks.unsuback_packet_id = 0;
	osal_log_warning("MQTT UNSUBACK timeout topic=%s",
			 mqtt_state.pending_unsubscribe_topic);
	(void)osal_bin_sem_give(mqtt_sync.unsuback);
}

static void handle_cmd_shutdown(void)
{
	/* The session the backend is about to close.  Captured before
	 * mqtt_disconnect_internal() hands out the DISCONNECT, because the close
	 * is reported to this same thread only after the callback returns. */
	hq_mqtt_backend_session_t *closing = mqtt_state.session;

	mqtt_disconnect_internal(false);

	/* A DISCONNECT that was just buffered still has to travel: the session
	 * closes on a later poll iteration, and only once the transport has
	 * flushed the packet and closed the connection has the broker received
	 * the DISCONNECT that suppresses the will.  Stopping the transport here
	 * would drop the buffered packet and turn this clean shutdown into the
	 * unclean termination the will exists for.  The close is reported to this
	 * thread, so waiting for it cannot deadlock; mqtt_backend_event_cb()
	 * stops the transport and releases the caller. */
	if (closing != NULL) {
		mqtt_state.closing_session = closing;
		mqtt_state.shutdown_awaiting_close = true;
		return;
	}

	hq_mqtt_backend_stop();
	(void)osal_bin_sem_give(mqtt_sync.shutdown_sem);
}

/* ---------- Command dispatch (transport poll thread) ---------------------- */

static void dispatch_cmd(const mqtt_cmd_t *cmd)
{
	switch (cmd->type) {
	case MQTT_CMD_TYPE_CONNECT:
		handle_cmd_connect();
		break;
	case MQTT_CMD_TYPE_DISCONNECT:
		handle_cmd_disconnect();
		break;
	case MQTT_CMD_TYPE_APPLY_CONFIG:
		handle_cmd_apply_config();
		break;
	case MQTT_CMD_TYPE_PUBLISH:
		handle_cmd_publish(cmd);
		break;
	case MQTT_CMD_TYPE_SUBSCRIBE:
		handle_cmd_subscribe(cmd);
		break;
	case MQTT_CMD_TYPE_UNSUBSCRIBE:
		handle_cmd_unsubscribe(cmd);
		break;
	case MQTT_CMD_TYPE_PING:
		handle_cmd_ping();
		break;
	case MQTT_CMD_TYPE_PUBACK_TIMEOUT:
		handle_cmd_puback_timeout();
		break;
	case MQTT_CMD_TYPE_SUBACK_TIMEOUT:
		handle_cmd_suback_timeout();
		break;
	case MQTT_CMD_TYPE_UNSUBACK_TIMEOUT:
		handle_cmd_unsuback_timeout();
		break;
	case MQTT_CMD_TYPE_SHUTDOWN:
		handle_cmd_shutdown();
		break;
	default:
		break;
	}
}

static void drain_command_queue(void)
{
	mqtt_cmd_t cmd;

	while (osal_queue_receive(mqtt_sync.cmd_queue, &cmd, 0) ==
	       OSAL_SUCCESS) {
		/* Replay only the persistent intents recorded up to this
		 * command's order, so an intent issued after the command was
		 * queued cannot overtake it.  Internal commands carry order 0
		 * and only flush after the queue is empty below. */
		sync_persistent_subscriptions(cmd.order);
		dispatch_cmd(&cmd);
	}

	/* Flush everything recorded after the last queued command. */
	sync_persistent_subscriptions(UINT32_MAX);
}

/* ---------- MQTT topic filter matching ------------------------------------ */

/* Matches an MQTT topic filter against a concrete topic name.  '+' matches
 * exactly one topic level and '#' matches the remaining levels.  The
 * transport delivers raw topic strings, so the matching belongs to the
 * protocol layer and not to a backend. */
bool mqtt_topic_matches(const char *filter, const char *topic)
{
	if (!filter || !topic)
		return false;

	while (*filter != '\0') {
		/* "a/#" matches "a" as well as "a/b/c". */
		if (filter[0] == '/' && filter[1] == '#' && filter[2] == '\0' &&
		    *topic == '\0')
			return true;
		if (*filter == '#')
			return true;
		if (*filter == '+') {
			while (*topic != '\0' && *topic != '/')
				topic++;
			filter++;
			continue;
		}
		if (*topic != *filter)
			return false;
		topic++;
		filter++;
	}

	return *topic == '\0';
}

/* ---------- MQTT event handling (transport poll thread) ------------------- */

static void handle_mqtt_message(const hq_mqtt_backend_event_t *event)
{
	char topic_str[MQTT_APP_TOPIC_MAX_LEN] = { 0 };
	/* Poll-thread-owned static storage: the backend contract guarantees a
	 * single poll thread, so the snapshot never lands on another thread's
	 * stack and the poll-task stack frame stays independent of
	 * MAX_SUBSCRIPTIONS. */
	static mqtt_message_callback_t callbacks[MAX_SUBSCRIPTIONS];
	size_t callback_count = 0;
	size_t topic_len = event->topic_len < sizeof(topic_str) - 1 ?
				   event->topic_len :
				   sizeof(topic_str) - 1;
	size_t payload_preview_len =
		event->payload_len < 120 ? event->payload_len : 120;

	if (event->topic != NULL)
		memcpy(topic_str, event->topic, topic_len);

	osal_log_info("MQTT RX topic=%s payload_len=%u payload=%.*s", topic_str,
		      (unsigned)event->payload_len, (int)payload_preview_len,
		      event->payload ? event->payload : "");

	if (mqtt_sub_lock_take()) {
		for (int i = 0; i < MAX_SUBSCRIPTIONS; i++) {
			if (mqtt_subscriptions[i].active &&
			    mqtt_subscriptions[i].callback &&
			    mqtt_topic_matches(mqtt_subscriptions[i].topic,
					       topic_str)) {
				callbacks[callback_count++] =
					mqtt_subscriptions[i].callback;
			}
		}
		mqtt_sub_lock_give();
	}

	for (size_t i = 0; i < callback_count; i++)
		callbacks[i](topic_str, event->payload, event->payload_len);
}

/* ---------- Backend event dispatch (transport poll thread) ---------------- */

static void
handle_backend_connect_rejected(const hq_mqtt_backend_event_t *event)
{
	osal_log_error("MQTT CONNACK rejected ack=%u",
		       (unsigned)event->connack_code);
	mqtt_notify_connect_failure(
		(event->connack_code == 4u || event->connack_code == 5u ||
		 event->connack_code == 0x86u || event->connack_code == 0x87u) ?
			MQTT_CONNECT_FAILURE_REASON_AUTH_REJECTED :
			MQTT_CONNECT_FAILURE_REASON_CONNACK_REJECTED);
	hq_mqtt_backend_abort(event->session);
}

static void mqtt_backend_event_cb(const hq_mqtt_backend_event_t *event,
				  void *user)
{
	(void)user;

	if (event == NULL)
		return;

	/* The wakeup is a request to drain the command queue; it is not tied to
	 * a session. */
	if (event->type == HQ_MQTT_BACKEND_EVENT_WAKEUP) {
		drain_command_queue();
		return;
	}

	/* The close of the session this side sent a DISCONNECT to: the transport
	 * has flushed the packet and closed the connection, so the broker
	 * suppresses the will.  handle_cmd_shutdown() is waiting for exactly this
	 * before it stops the transport.  Checked before the stale-session guard
	 * below, because that guard ignores sessions the state no longer
	 * references. */
	if (event->type == HQ_MQTT_BACKEND_EVENT_CLOSED &&
	    event->session == mqtt_state.closing_session) {
		bool finishing = mqtt_state.shutdown_awaiting_close;

		mqtt_state.closing_session = NULL;
		if (finishing) {
			mqtt_state.shutdown_awaiting_close = false;
			hq_mqtt_backend_stop();
			(void)osal_bin_sem_give(mqtt_sync.shutdown_sem);
		}
		return;
	}

	/* Ignore events from stale (already replaced) sessions. */
	if (event->session == NULL || event->session != mqtt_state.session)
		return;

	switch (event->type) {
	case HQ_MQTT_BACKEND_EVENT_TRANSPORT_OPEN:
		/* Deinitialization invalidates an approved candidate before it asks
		 * the poll thread to stop.  Do not fall back to mutable global
		 * configuration for a connection event that raced with that stop. */
		if (!mqtt_state.initialized || mqtt_state.shutdown_requested)
			hq_mqtt_backend_abort(event->session);
		break;

	case HQ_MQTT_BACKEND_EVENT_CONNECTED:
		mqtt_connected();
		break;

	case HQ_MQTT_BACKEND_EVENT_CONNACK_REJECTED:
		handle_backend_connect_rejected(event);
		break;

	case HQ_MQTT_BACKEND_EVENT_CLOSED:
		mqtt_disconnected(MQTT_DISCONNECT_REASON_REMOTE_CLOSE);
		break;

	case HQ_MQTT_BACKEND_EVENT_ERROR:
		mqtt_disconnected(MQTT_DISCONNECT_REASON_ERROR);
		break;

	case HQ_MQTT_BACKEND_EVENT_SUBACK:
		note_suback(event->packet_id, event->suback_code);
		if (!mqtt_acks.suback_pending || event->packet_id == 0 ||
		    event->packet_id != mqtt_acks.suback_packet_id)
			break;
		mqtt_acks.suback_pending = false;
		mqtt_acks.suback_packet_id = 0;
		/* A refusal fails the blocking mqtt_app_subscribe(). */
		mqtt_acks.suback_received = event->suback_code < 0x80u;
		(void)osal_timer_stop(mqtt_timers.suback, 0);
		(void)osal_bin_sem_give(mqtt_sync.suback);
		break;

	case HQ_MQTT_BACKEND_EVENT_UNSUBACK:
		if (!mqtt_acks.unsuback_pending || event->packet_id == 0 ||
		    event->packet_id != mqtt_acks.unsuback_packet_id)
			break;
		mqtt_acks.unsuback_pending = false;
		mqtt_acks.unsuback_packet_id = 0;
		mqtt_acks.unsuback_received = true;
		(void)osal_timer_stop(mqtt_timers.unsuback, 0);
		(void)osal_bin_sem_give(mqtt_sync.unsuback);
		break;

	case HQ_MQTT_BACKEND_EVENT_PUBACK:
		note_puback(event->packet_id);
		mqtt_acks.puback_received = true;
		(void)osal_timer_stop(mqtt_timers.puback, 0);
		(void)osal_bin_sem_give(mqtt_sync.puback);
		break;

	case HQ_MQTT_BACKEND_EVENT_MESSAGE:
		handle_mqtt_message(event);
		break;

	default:
		break;
	}
}

/* ---------- Config change callback ---------------------------------------- */

static void config_update_callback(void)
{
	if (!mqtt_state.initialized)
		return;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_APPLY_CONFIG);
}

static void apply_connection_policy(const mqtt_connection_policy_t *policy)
{
	uint16_t keepalive_sec = DEFAULT_KEEPALIVE_SEC;
	uint32_t reconnect_initial_ms = DEFAULT_RECONNECT_INITIAL_DELAY_MS;
	uint32_t reconnect_max_ms = DEFAULT_RECONNECT_MAX_DELAY_MS;
	bool reconnect_backoff = false;

	if (policy != NULL) {
		keepalive_sec = policy->keepalive_sec;
		reconnect_initial_ms = policy->reconnect_initial_delay_ms;
		reconnect_max_ms = policy->reconnect_max_delay_ms;
		reconnect_backoff = policy->reconnect_exponential_backoff;
	}

	keepalive_sec = clamp_keepalive_sec(keepalive_sec);
	reconnect_initial_ms = clamp_reconnect_delay_ms(
		reconnect_initial_ms, DEFAULT_RECONNECT_INITIAL_DELAY_MS);
	reconnect_max_ms = clamp_reconnect_delay_ms(
		reconnect_max_ms, DEFAULT_RECONNECT_MAX_DELAY_MS);

	if (reconnect_max_ms < reconnect_initial_ms)
		reconnect_max_ms = reconnect_initial_ms;

	mqtt_state.keepalive_sec = keepalive_sec;
	mqtt_state.reconnect_initial_delay_ms = reconnect_initial_ms;
	mqtt_state.reconnect_max_delay_ms = reconnect_max_ms;
	mqtt_state.reconnect_exponential_backoff = reconnect_backoff;
	mqtt_state.reconnect_attempt = 0;

	mqtt_policy.keepalive_sec = keepalive_sec;
	mqtt_policy.reconnect_initial_delay_ms = reconnect_initial_ms;
	mqtt_policy.reconnect_max_delay_ms = reconnect_max_ms;
	mqtt_policy.reconnect_exponential_backoff = reconnect_backoff;
}

/* ---------- Timer/sync creation ------------------------------------------- */

static bool create_timers(void)
{
	if (osal_timer_create(&mqtt_timers.puback, "mqtt_puback",
			      TIMEOUT_DEFAULT_MS, true, puback_timer_callback,
			      NULL, NULL, 0) != OSAL_SUCCESS)
		goto fail;
	if (osal_timer_create(&mqtt_timers.suback, "mqtt_suback",
			      TIMEOUT_DEFAULT_MS, false, suback_timer_callback,
			      NULL, NULL, 0) != OSAL_SUCCESS)
		goto fail_puback;
	if (osal_timer_create(&mqtt_timers.unsuback, "mqtt_unsuback",
			      TIMEOUT_DEFAULT_MS, false,
			      unsuback_timer_callback, NULL, NULL,
			      0) != OSAL_SUCCESS)
		goto fail_suback;
	if (osal_timer_create(&mqtt_timers.reconnect, "mqtt_reconnect",
			      DEFAULT_RECONNECT_INITIAL_DELAY_MS, false,
			      reconnect_timer_cb, NULL, NULL,
			      0) != OSAL_SUCCESS)
		goto fail_unsuback;
	if (osal_timer_create(&mqtt_timers.ping, "mqtt_ping",
			      compute_ping_interval_ms(DEFAULT_KEEPALIVE_SEC),
			      true, ping_timer_cb, NULL, NULL,
			      0) != OSAL_SUCCESS)
		goto fail_reconnect;
	return true;

fail_reconnect:
	(void)osal_timer_delete(mqtt_timers.reconnect, 0);
fail_unsuback:
	(void)osal_timer_delete(mqtt_timers.unsuback, 0);
fail_suback:
	(void)osal_timer_delete(mqtt_timers.suback, 0);
fail_puback:
	(void)osal_timer_delete(mqtt_timers.puback, 0);
fail:
	memset(&mqtt_timers, 0, sizeof(mqtt_timers));
	return false;
}

static void destroy_timers(void)
{
	(void)osal_timer_delete(mqtt_timers.puback, 0);
	(void)osal_timer_delete(mqtt_timers.suback, 0);
	(void)osal_timer_delete(mqtt_timers.unsuback, 0);
	(void)osal_timer_delete(mqtt_timers.reconnect, 0);
	(void)osal_timer_delete(mqtt_timers.ping, 0);
	memset(&mqtt_timers, 0, sizeof(mqtt_timers));
}

static bool create_sync_objects(void)
{
	if (osal_queue_create(&mqtt_sync.cmd_queue, "mqtt_cmd_q",
			      COMMAND_QUEUE_SIZE,
			      sizeof(mqtt_cmd_t)) != OSAL_SUCCESS)
		goto fail;
	if (osal_bin_sem_create(&mqtt_sync.puback, "mqtt_puback_sem",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS)
		goto fail_cmd_queue;
	if (osal_bin_sem_create(&mqtt_sync.suback, "mqtt_suback_sem",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS)
		goto fail_puback;
	if (osal_bin_sem_create(&mqtt_sync.unsuback, "mqtt_unsuback_sem",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS)
		goto fail_suback;
	if (osal_bin_sem_create(&mqtt_sync.shutdown_sem, "mqtt_shutdown_sem",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS)
		goto fail_unsuback;
	return true;

fail_unsuback:
	(void)osal_bin_sem_delete(mqtt_sync.unsuback);
fail_suback:
	(void)osal_bin_sem_delete(mqtt_sync.suback);
fail_puback:
	(void)osal_bin_sem_delete(mqtt_sync.puback);
fail_cmd_queue:
	(void)osal_queue_delete(mqtt_sync.cmd_queue);
fail:
	memset(&mqtt_sync, 0, sizeof(mqtt_sync));
	return false;
}

static void destroy_sync_objects(void)
{
	(void)osal_queue_delete(mqtt_sync.cmd_queue);
	(void)osal_bin_sem_delete(mqtt_sync.puback);
	(void)osal_bin_sem_delete(mqtt_sync.suback);
	(void)osal_bin_sem_delete(mqtt_sync.unsuback);
	(void)osal_bin_sem_delete(mqtt_sync.shutdown_sem);
	memset(&mqtt_sync, 0, sizeof(mqtt_sync));
}

/* ---------- Public API ---------------------------------------------------- */

void mqtt_app_init(void)
{
	if (mqtt_state.initialized)
		return;

	/* A candidate is scoped to one transport session.  Invalidate any
	 * interrupted apply-config operation before a fresh session can connect. */
	mqtt_set_pending_candidate_valid(false);

	/* Ensure defaults + persisted config are loaded even if caller did not
	 * explicitly invoke mqtt_config_init() before mqtt_app_init(). */
	mqtt_config_init();

	mqtt_config_set_callback(config_update_callback);

	if (!create_timers()) {
		osal_log_error("MQTT timer creation failed");
		goto err_timers;
	}

	if (!create_sync_objects()) {
		osal_log_error("MQTT sync object creation failed");
		goto err_sync;
	}

	memset(&mqtt_acks, 0, sizeof(mqtt_acks));
	apply_connection_policy(&mqtt_policy);
	mqtt_state.reconnect_enabled = true;
	mqtt_state.shutdown_requested = false;

	/* Register the transport event sink and start the backend service.  The
	 * backend creates its control (wakeup) connection from within the
	 * transport poll thread; the start call blocks until it is usable. */
	hq_mqtt_backend_set_event_handler(mqtt_backend_event_cb, NULL);
	if (!hq_mqtt_backend_start()) {
		osal_log_error("MQTT control connection init timeout");
		goto err_init;
	}

	mqtt_state.initialized = true;

	/* Queue the initial CONNECT command */
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_CONNECT);
	return;

err_init:
	destroy_sync_objects();
err_sync:
	destroy_timers();
err_timers:
	mqtt_config_set_callback(NULL);
}

void mqtt_app_deinit(void)
{
	/* Invalidate first, even when initialization already failed or shutdown
	 * was previously requested.  This prevents a candidate approved by an old
	 * session from being consumed by a later mqtt_app_init(). */
	mqtt_set_pending_candidate_valid(false);

	if (!mqtt_state.initialized)
		return;

	mqtt_state.initialized = false;
	mqtt_config_set_callback(NULL);

	/* Request shutdown via wakeup and wait.  The shutdown command completes
	 * only after the transport reported the close of the session it sent the
	 * MQTT DISCONNECT to, which is what keeps the broker from publishing the
	 * last will of a clean shutdown (see handle_cmd_shutdown()).  The wait is
	 * bounded, so a transport that never reports the close delays the
	 * shutdown but cannot block it. */
	mqtt_state.shutdown_requested = true;
	mqtt_queue_cmd_wakeup(MQTT_CMD_TYPE_SHUTDOWN);
	(void)osal_bin_sem_timed_wait(mqtt_sync.shutdown_sem,
				      MQTT_CLEAN_CLOSE_TIMEOUT_MS);

	/* Stopping the backend stays the poll thread's job: it owns the control
	 * connection, and hq_mqtt_backend_stop() here would race with Mongoose
	 * freeing that connection.  Only the timeout path leaves it running. */

	/* Non-persistent subscriptions belong to the stopped session; persistent
	 * ones are consumer ownership state and survive for the next connect. */
	clear_nonpersistent_subscriptions();
	discard_pending_unsubs();
	if (mqtt_sub_lock_take()) {
		memset(mqtt_tracked, 0, sizeof(mqtt_tracked));
		mqtt_sub_lock_give();
	}

	/* Reset the state BEFORE the synchronization objects go away: a close
	 * reported from here on finds closing_session cleared and is dropped as
	 * stale, so it can no longer signal a deleted semaphore. */
	memset(&mqtt_state, 0, sizeof(mqtt_state));
	memset(&mqtt_acks, 0, sizeof(mqtt_acks));
	destroy_timers();
	destroy_sync_objects();
}

bool mqtt_app_subscribe(const char *topic, int qos,
			mqtt_message_callback_t callback, uint32_t timeout_ms)
{
	mqtt_cmd_t cmd = { 0 };
	uint32_t generation = 0;

	if (!mqtt_state.initialized || !mqtt_state.connected || !topic ||
	    !callback) {
		return false;
	}

	if (!mqtt_sub_lock_take())
		return false;

	mqtt_subscription_t *existing = find_subscription(topic);
	if (existing) {
		existing->callback = callback;
		existing->qos = qos;
		existing->generation = ++mqtt_sub_generation;
		remove_pending_unsub_locked(topic);
		mqtt_sub_lock_give();
		return true;
	}

	mqtt_subscription_t *sub = find_free_subscription_slot();
	if (!sub) {
		osal_log_error("MQTT no free subscription slots");
		mqtt_sub_lock_give();
		return false;
	}

	strncpy(sub->topic, topic, sizeof(sub->topic) - 1);
	sub->topic[sizeof(sub->topic) - 1] = '\0';
	sub->qos = qos;
	sub->callback = callback;
	sub->active = true;
	sub->persistent = false;
	sub->needs_subscribe = false;
	sub->ack_state = MQTT_SUBSCRIPTION_PENDING;
	sub->packet_id = 0;
	sub->generation = ++mqtt_sub_generation;
	generation = sub->generation;
	cmd.order = ++mqtt_sub_generation;
	remove_pending_unsub_locked(topic);

	/*
	 * Drain stale SUBACK signals and clear ACK flag so the wait below tracks
	 * only this SUBSCRIBE request.  The command is queued under the same lock
	 * that orders persistent intents, so a registration issued after this
	 * call cannot be replayed ahead of the SUBSCRIBE.
	 */
	while (osal_bin_sem_timed_wait(mqtt_sync.suback, 0) == OSAL_SUCCESS) {
	}
	mqtt_acks.suback_received = false;

	/* Queue SUBSCRIBE command and wake the transport poll thread */
	cmd.type = MQTT_CMD_TYPE_SUBSCRIBE;
	cmd.qos = qos;
	strncpy(cmd.topic, topic, sizeof(cmd.topic) - 1);
	cmd.topic[sizeof(cmd.topic) - 1] = '\0';
	(void)osal_queue_send(mqtt_sync.cmd_queue, &cmd, 0);
	mqtt_sub_lock_give();
	hq_mqtt_backend_wakeup();

	(void)osal_timer_change_period(mqtt_timers.suback, timeout_ms, 0);
	(void)osal_timer_start(mqtt_timers.suback, 0);

	if (osal_bin_sem_timed_wait(mqtt_sync.suback, timeout_ms + 100) !=
		    OSAL_SUCCESS ||
	    !mqtt_acks.suback_received) {
		if (mqtt_sub_lock_take()) {
			mqtt_subscription_t *failed_sub =
				find_subscription(topic);
			/* Only the registration this call created may be
			 * rolled back: a newer registration of the same topic
			 * (e.g. a persistent upgrade issued while this call
			 * was waiting) owns the slot now. */
			if (failed_sub && failed_sub->generation == generation)
				clear_subscription(failed_sub);
			mqtt_sub_lock_give();
		}
		return false;
	}

	return true;
}

bool mqtt_app_unsubscribe(const char *topic, uint32_t timeout_ms)
{
	mqtt_cmd_t cmd = { 0 };
	uint32_t generation;

	if (!mqtt_state.initialized || !mqtt_state.connected || !topic)
		return false;

	if (!mqtt_sub_lock_take())
		return false;

	mqtt_subscription_t *sub = find_subscription(topic);
	if (!sub) {
		mqtt_sub_lock_give();
		return false;
	}
	generation = sub->generation;
	cmd.order = ++mqtt_sub_generation;

	/*
	 * Drain any stale UNSUBACK signal from previous operations so this wait
	 * reflects only the current UNSUBSCRIBE transaction.  Queueing under the
	 * same lock that orders persistent intents keeps a later re-registration
	 * from being replayed ahead of this UNSUBSCRIBE.
	 */
	while (osal_bin_sem_timed_wait(mqtt_sync.unsuback, 0) == OSAL_SUCCESS) {
	}
	mqtt_acks.unsuback_received = false;

	/* Queue UNSUBSCRIBE command and wake the transport poll thread */
	cmd.type = MQTT_CMD_TYPE_UNSUBSCRIBE;
	strncpy(cmd.topic, topic, sizeof(cmd.topic) - 1);
	cmd.topic[sizeof(cmd.topic) - 1] = '\0';
	(void)osal_queue_send(mqtt_sync.cmd_queue, &cmd, 0);
	mqtt_sub_lock_give();
	hq_mqtt_backend_wakeup();

	(void)osal_timer_change_period(mqtt_timers.unsuback, timeout_ms, 0);
	(void)osal_timer_start(mqtt_timers.unsuback, 0);

	if (osal_bin_sem_timed_wait(mqtt_sync.unsuback, timeout_ms + 100) !=
		    OSAL_SUCCESS ||
	    !mqtt_acks.unsuback_received) {
		return false;
	}

	if (mqtt_sub_lock_take()) {
		mqtt_subscription_t *done_sub = find_subscription(topic);
		bool resync = false;

		/* Only the registration this UNSUBSCRIBE was issued against may
		 * be removed: a re-registration of the same topic that arrived
		 * while this call was waiting owns the slot now.  If such a newer
		 * registration exists, mark it dirty so the poll thread replays
		 * its SUBSCRIBE after this UNSUBSCRIBE reached the broker. */
		if (done_sub && done_sub->generation == generation) {
			clear_subscription(done_sub);
		} else if (done_sub) {
			done_sub->needs_subscribe = true;
			resync = mqtt_state.initialized && mqtt_state.connected;
		}
		mqtt_sub_lock_give();
		if (resync)
			hq_mqtt_backend_wakeup();
	}
	return true;
}

bool mqtt_app_subscribe_persistent(const char *topic, int qos,
				   mqtt_message_callback_t callback)
{
	bool connected;

	if (!topic || topic[0] == '\0' || !callback)
		return false;
	if (strlen(topic) >= MQTT_APP_TOPIC_MAX_LEN)
		return false;

	if (!mqtt_sub_lock_take())
		return false;

	mqtt_subscription_t *sub = find_subscription(topic);
	if (sub) {
		sub->callback = callback;
		sub->qos = qos;
		sub->persistent = true;
		sub->needs_subscribe = true;
		sub->ack_state = MQTT_SUBSCRIPTION_PENDING;
		sub->packet_id = 0;
		sub->generation = ++mqtt_sub_generation;
	} else {
		sub = find_free_subscription_slot();
		if (!sub) {
			osal_log_error("MQTT no free subscription slots");
			mqtt_sub_lock_give();
			return false;
		}

		strncpy(sub->topic, topic, sizeof(sub->topic) - 1);
		sub->topic[sizeof(sub->topic) - 1] = '\0';
		sub->qos = qos;
		sub->callback = callback;
		sub->active = true;
		sub->persistent = true;
		sub->needs_subscribe = true;
		sub->ack_state = MQTT_SUBSCRIPTION_PENDING;
		sub->packet_id = 0;
		sub->generation = ++mqtt_sub_generation;
	}

	remove_pending_unsub_locked(topic);

	connected = mqtt_state.initialized && mqtt_state.connected;
	mqtt_sub_lock_give();

	if (connected)
		hq_mqtt_backend_wakeup();

	return true;
}

bool mqtt_app_unsubscribe_persistent(const char *topic)
{
	bool connected;
	mqtt_subscription_t saved;

	if (!topic || topic[0] == '\0')
		return false;
	if (strlen(topic) >= MQTT_APP_TOPIC_MAX_LEN)
		return false;

	if (!mqtt_sub_lock_take())
		return false;

	mqtt_subscription_t *sub = find_subscription(topic);
	if (!sub || !sub->persistent) {
		mqtt_sub_lock_give();
		return false;
	}

	connected = mqtt_state.initialized && mqtt_state.connected;
	if (connected) {
		saved = *sub;
		clear_subscription(sub);
		if (!add_pending_unsub_locked(topic,
					      ++mqtt_sub_generation)) {
			*sub = saved;
			mqtt_sub_lock_give();
			return false;
		}
	} else {
		clear_subscription(sub);
	}

	mqtt_sub_lock_give();

	if (connected)
		hq_mqtt_backend_wakeup();

	return true;
}

mqtt_subscription_state_t mqtt_app_subscription_state(const char *topic)
{
	mqtt_subscription_state_t state = MQTT_SUBSCRIPTION_NONE;

	if (!topic || !mqtt_sub_lock_take())
		return state;

	const mqtt_subscription_t *sub = find_subscription(topic);
	if (sub)
		state = (mqtt_subscription_state_t)sub->ack_state;
	mqtt_sub_lock_give();
	return state;
}

/* Queue one publication; a non-NULL @p out_ticket tracks it. */
static bool queue_publish(const char *topic, const char *message, int qos,
			  bool retain, mqtt_publish_ticket_t *out_ticket)
{
	mqtt_tracked_publish_t *tracked = NULL;

	if (!mqtt_state.initialized || !topic || !message)
		return false;

	if (qos != 0 && qos != 1)
		return false;

	mqtt_cmd_t cmd = { 0 };

	if (strlen(topic) >= sizeof(cmd.topic) ||
	    strlen(message) >= sizeof(cmd.message))
		return false;

	if (!mqtt_sub_lock_take())
		return false;

	if (out_ticket != NULL) {
		tracked = tracked_room();
		if (tracked == NULL) {
			mqtt_sub_lock_give();
			return false;
		}
	}

	cmd.type = MQTT_CMD_TYPE_PUBLISH;
	cmd.order = ++mqtt_sub_generation;
	strncpy(cmd.topic, topic, sizeof(cmd.topic) - 1);
	strncpy(cmd.message, message, sizeof(cmd.message) - 1);
	cmd.topic[sizeof(cmd.topic) - 1] = '\0';
	cmd.message[sizeof(cmd.message) - 1] = '\0';
	cmd.qos = qos;
	cmd.retain = retain;

	if (osal_queue_send(mqtt_sync.cmd_queue, &cmd, 0) != OSAL_SUCCESS) {
		mqtt_sub_lock_give();
		return false;
	}
	if (tracked != NULL) {
		tracked->ticket = cmd.order;
		tracked->packet_id = 0;
		tracked->state = MQTT_PUBLISH_PENDING;
		*out_ticket = cmd.order;
	}
	mqtt_sub_lock_give();

	hq_mqtt_backend_wakeup();
	return true;
}

bool mqtt_app_publish(const char *topic, const char *message, int qos,
		      bool retain)
{
	return queue_publish(topic, message, qos, retain, NULL);
}

bool mqtt_app_publish_tracked(const char *topic, const char *message,
			      bool retain, mqtt_publish_ticket_t *out_ticket)
{
	if (out_ticket == NULL)
		return false;
	return queue_publish(topic, message, 1, retain, out_ticket);
}

mqtt_publish_state_t mqtt_app_publish_state(mqtt_publish_ticket_t ticket)
{
	mqtt_publish_state_t state = MQTT_PUBLISH_LOST;
	mqtt_tracked_publish_t *entry;

	if (ticket == 0 || !mqtt_sub_lock_take())
		return state;
	entry = find_tracked(ticket);
	if (entry != NULL) {
		state = (mqtt_publish_state_t)entry->state;
		if (state != MQTT_PUBLISH_PENDING)
			memset(entry, 0, sizeof(*entry));
	}
	mqtt_sub_lock_give();
	return state;
}

void mqtt_app_publish_release(mqtt_publish_ticket_t ticket)
{
	mqtt_tracked_publish_t *entry;

	if (ticket == 0 || !mqtt_sub_lock_take())
		return;
	entry = find_tracked(ticket);
	if (entry != NULL)
		memset(entry, 0, sizeof(*entry));
	mqtt_sub_lock_give();
}

bool mqtt_app_post_data(const char *topic, const char *message, int qos)
{
	return mqtt_app_publish(topic, message, qos, false);
}

bool mqtt_app_is_connected(void)
{
	return mqtt_state.initialized && mqtt_state.connected;
}

void mqtt_app_set_connect_callback(mqtt_connect_callback_t cb)
{
	if (!mqtt_registry_lock_take())
		return;
	mqtt_callbacks.connect_cb = cb;
	mqtt_registry_lock_give();
}

void mqtt_app_set_disconnect_callback(mqtt_disconnect_callback_t cb)
{
	if (!mqtt_registry_lock_take())
		return;
	mqtt_callbacks.disconnect_cb = cb;
	mqtt_registry_lock_give();
}

void mqtt_app_set_connect_failure_callback(mqtt_connect_failure_callback_t cb)
{
	if (!mqtt_registry_lock_take())
		return;
	mqtt_callbacks.connect_failure_cb = cb;
	mqtt_registry_lock_give();
}

void mqtt_app_set_safety_callbacks(mqtt_connect_callback_t connect_cb,
				   mqtt_disconnect_callback_t disconnect_cb,
				   mqtt_connect_failure_callback_t failure_cb)
{
	if (!mqtt_registry_lock_take())
		return;

	/* Idempotent whole-set replacement: a repeated call with the same
	 * callbacks leaves exactly one registered observer set. */
	mqtt_safety_callbacks.connect_cb = connect_cb;
	mqtt_safety_callbacks.disconnect_cb = disconnect_cb;
	mqtt_safety_callbacks.connect_failure_cb = failure_cb;

	mqtt_registry_lock_give();
}

void mqtt_app_set_config_validation_callback(
	mqtt_config_validation_callback_t cb)
{
	if (!mqtt_registry_lock_take())
		return;
	mqtt_config_validator = cb;
	mqtt_registry_lock_give();
}

bool mqtt_app_set_will(const mqtt_will_t *will)
{
	size_t topic_len = 0;
	size_t payload_len = 0;

	/* Validate the whole description before touching any state: a rejected
	 * registration must leave a previously registered will exactly as it was. */
	if (will != NULL) {
		if (will->topic == NULL)
			return false;
		topic_len = strlen(will->topic);
		if (topic_len == 0 || topic_len > MQTT_APP_WILL_TOPIC_MAX_LEN)
			return false;
		if (will->payload != NULL) {
			payload_len = strlen(will->payload);
			if (payload_len > MQTT_APP_WILL_PAYLOAD_MAX_LEN)
				return false;
		}
		if (will->qos != 0 && will->qos != 1)
			return false;
	}

	if (!mqtt_will_lock_take())
		return false;

	if (will == NULL) {
		memset(&mqtt_will, 0, sizeof(mqtt_will));
	} else {
		memset(&mqtt_will, 0, sizeof(mqtt_will));
		memcpy(mqtt_will.topic, will->topic, topic_len);
		mqtt_will.topic[topic_len] = '\0';
		if (will->payload != NULL && payload_len > 0) {
			memcpy(mqtt_will.payload, will->payload, payload_len);
			mqtt_will.payload[payload_len] = '\0';
		}
		mqtt_will.qos = will->qos;
		mqtt_will.retain = will->retain;
		mqtt_will.active = true;
	}

	mqtt_will_lock_give();
	return true;
}

void mqtt_app_set_connection_policy(const mqtt_connection_policy_t *policy)
{
	apply_connection_policy(policy);
}
