/**
 *******************************************************************************
 * @file    nodered_integration.c
 * @brief   Node-RED bridge (hq/v1 topic contract) implementation of
 *          hq_integration.h
 *
 * The component is the third implementation of the integration contract and
 * owns the hq/v1 topic namespace: meta, availability and state under
 * hq/v1/<site_id>/<device_id>/. This build of the component implements the
 * session half of the contract:
 *
 *   - init          -> configuration validation, the availability last will
 *                      (mqtt_app_set_will()) and the broker session,
 *   - on connect    -> `meta` (retained), `availability` = `online` (retained)
 *                      and the last state document (retained), in that order,
 *                      on every (re)connect,
 *   - publish_state -> the caller's document wrapped into the `state_payload`
 *                      envelope of contracts/mqtt.asyncapi.yaml, retained,
 *   - on_command    -> the persistent subscription of
 *                      `hq/v1/<site_id>/<device_id>/cmd/+`; every command is
 *                      checked against the `command_payload` envelope, handed
 *                      to the registered handler with its `params` object and
 *                      answered on `.../cmd/<name>/res` with a
 *                      `command_result_payload`; a command nothing handles is
 *                      answered `unknown_command`, a deferred one that is not
 *                      completed in time `timeout`,
 *   - deinit        -> `offline` (retained) and the MQTT DISCONNECT,
 *   - status        -> READY once `meta` has been published for the session.
 *
 * The state document
 * ------------------
 * hq_integration_publish_state() takes the entity states of the device, keyed
 * by entity instance identifier:
 *
 *     { "out1": { "on": true }, "in1": { "active": false } }
 *
 * and publishes the state_payload envelope around them:
 *
 *     { "v": 1, "ts": 1234, "failsafe": false,
 *       "entities": { "out1": { "on": true }, "in1": { "active": false } } }
 *
 * The device-wide members of the envelope that the adapter cannot know are
 * lifted out of the caller's document when it carries them: a boolean
 * `failsafe`, an object `params`, and from a gateway an array `rejected_nodes`
 * and a number `oversize_state_nodes` (all reserved names). Every other member
 * of the document is the `entities` object of the envelope.
 *
 * `ts` is the device clock in milliseconds: the wall clock of the contract
 * (milliseconds since the Unix epoch) once a controller heartbeat has been
 * consumed, the uptime of the device before it.
 *
 * The wall clock
 * --------------
 * The device has no RTC and the local network has no NTP server, so the wall
 * clock is the `ts` of the last game-controller heartbeat plus the uptime
 * elapsed since it arrived. Before the first heartbeat the clock is unknown
 * and `expires_at` of a command is not checked; afterwards a command whose
 * `expires_at` lies in the past is rejected with code `expired`.
 *
 * Idempotency
 * -----------
 * The last CONFIG_HQ_NODERED_COMMAND_WINDOW command_id values are kept with
 * the result the device answered. QoS 1 delivers a command twice; a duplicate
 * is answered from the window and never reaches the handler again. Every
 * command_id a valid envelope can carry is kept, whatever its length: the
 * envelope bounds it only by the size of the message it arrived in.
 *
 * The game-controller heartbeat is consumed when the configuration names a
 * `room_id`: the integration subscribes to
 * `hq/v1/<site_id>/<room_id>/gm/heartbeat`, validates the payload, takes its
 * `ts` as the wall clock and delivers it to the registered
 * hq_integration_heartbeat_fn_t.
 *
 * Events
 * ------
 * hq_integration_publish_event() publishes an event_payload on
 * `hq/v1/<site_id>/<device_id>/event` (QoS 1, never retained). The document
 * carries a sequence number that only ever moves forward and an `event_id` of
 * `<boot id>-<seq>`, where the boot id is a random number drawn at init() that
 * identifies this start of the device, so a consumer can de-duplicate a
 * redelivery and still tell apart an event of the previous boot. The counter does not wrap: the event numbered
 * UINT32_MAX is the last one of a boot and the next publication is refused.
 *
 * The documents of the contract are built whole or not at all: a member that
 * cannot be allocated fails the publication instead of putting a document the
 * schema refuses on the wire, and a refused event does not spend its sequence
 * number.
 *
 * Health
 * ------
 * The `health` document (QoS 0, not retained) is published every
 * CONFIG_HQ_NODERED_HEALTH_PERIOD_S seconds (0 switches it off) by an OSAL
 * timer: uptime, the number of reconnects of the session and, when the
 * platform reports it (osal_task_get_free_heap_bytes()), the free heap. Its
 * snapshot is taken under the state lock in one piece, so the uptime and the
 * clock fields always describe the same point in time.
 *
 * Child devices
 * --------------
 * A child behind the gateway is its own device in the hq/v1 namespace
 * (`hq/v1/<site>/<child id>/...`): its own retained `meta` (with `via` = the
 * gateway id), `availability` and `state`, its event topic and its command
 * topic. Children start offline when added and are re-announced on every
 * reconnect; the broker last will covers the gateway only, so every child's
 * availability is republished with its meta as well. Every child has a
 * persistent subscription of its own (`hq/v1/<site>/<child id>/cmd/+`), so a
 * broker ACL limited to the gateway and its children grants all of them;
 * hq_integration_remove_child() drops it, publishes `offline` and clears the child's
 * retained meta, availability and state topics with empty retained payloads.
 * The removed child keeps its slot as a tombstone until the broker
 * acknowledged the three clears: the transport discards a publication it
 * accepted when the session drops before it was sent, so a lost one is sent
 * again, with `offline`, on the next connect.
 *
 * The transport is plaintext `mqtt://`: TLS and per-device certificates are
 * outside the POC (docs/ESCAPE_ROOM_POC.md §1.3), so a TLS endpoint is rejected
 * instead of being negotiated without verification.
 *******************************************************************************
 */

#include "hq_integration.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_random.h"
#else
#include <sys/random.h>
#include <time.h>
#endif

#include "cJSON.h"
#include "hq_config.h"
#include "mqtt_app.h"
#include "mqtt_config.h"
#include "osal_bin_sem.h"
#include "osal_log.h"
#include "osal_mutex.h"
#include "osal_task.h"
#include "osal_timer.h"

/* ------------------------------------------------------------------------- */
/* Bounds and defaults                                                       */
/* ------------------------------------------------------------------------- */

/** QoS of the retained meta, availability and state publications. */
#define NODERED_PUBLISH_QOS 1

/** QoS of the command subscription and of the command result publications. */
#define NODERED_COMMAND_QOS 1

/** QoS of the game-controller heartbeat subscription (game_heartbeat: 0). */
#define NODERED_HEARTBEAT_QOS 0

/** QoS of the event publications (device_event: 1). */
#define NODERED_EVENT_QOS 1

/** QoS of the health publications (device_health: 0). */
#define NODERED_HEALTH_QOS 0

#ifndef CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#define CONFIG_MQTT_APP_MESSAGE_MAX_LEN 1536
#endif

/**
 * Longest document the bridge publishes on the wire: one MQTT message
 * (#CONFIG_MQTT_APP_MESSAGE_MAX_LEN includes the NUL). A larger document is
 * refused where it is built instead of failing on the publication.
 */
#define NODERED_MESSAGE_MAX_BYTES ((size_t)CONFIG_MQTT_APP_MESSAGE_MAX_LEN)

/**
 * Longest command payload accepted from the broker: one MQTT message
 * (#CONFIG_MQTT_APP_MESSAGE_MAX_LEN includes the NUL), the bound the transport
 * itself enforces on what it delivers, so no valid command is refused because
 * of a smaller local limit.
 */
#define NODERED_COMMAND_PAYLOAD_MAX_BYTES ((size_t)CONFIG_MQTT_APP_MESSAGE_MAX_LEN)

/**
 * Bound of the correlation identifier echoed in a command result: the complete
 * incoming transport message. A `corr_id` that arrives in a valid envelope is
 * decoded by cJSON from that message, and JSON decoding never expands a string
 * (escapes and `\u` escapes only shrink), so no valid identifier is refused by
 * a smaller local limit. A result that then no longer fits one message is a
 * publication-size problem of the transport, not of the command.
 */
#define NODERED_CORR_ID_MAX_LEN (NODERED_COMMAND_PAYLOAD_MAX_BYTES - 1u)

/** Default keepalive when the configuration does not name one. */
#define NODERED_DEFAULT_KEEPALIVE_SEC 60u

#define NODERED_DEFAULT_RECONNECT_INITIAL_DELAY_MS 30000u
#define NODERED_DEFAULT_RECONNECT_MAX_DELAY_MS 300000u

/** Site namespace of the topic contract when the configuration is silent. */
#define NODERED_DEFAULT_SITE_ID "default"

/** Availability messages of the device availability topic. */
#define NODERED_AVAILABILITY_ONLINE "online"
#define NODERED_AVAILABILITY_OFFLINE "offline"

/**
 * Time the transport gets to flush the `offline` availability message of the
 * clean shutdown before the session is stopped.
 *
 * The availability topic is reported at both ends of a session: an unclean loss
 * by the broker last will (register_availability_will()), the orderly shutdown
 * by an explicit publication, because the MQTT DISCONNECT that ends the session
 * suppresses the will. The clean message is queued, so the transport is given
 * this bounded window to put it on the wire: MQTT has no notion of "flush"
 * beyond that.
 */
#define NODERED_OFFLINE_FLUSH_MS 100u

/**
 * Period of the timer that retries the announcements the bounded transport
 * command queue refused.
 *
 * The queue cannot drain while the connect callback runs on the transport poll
 * thread, so the documents that did not fit stay pending. Nothing else is
 * guaranteed to call an API function afterwards (the health publication may be
 * switched off and the application idle), so this timer wakes a task that hands
 * the rest over on its own until nothing is pending or the session is down.
 */
#define NODERED_PENDING_RETRY_PERIOD_MS 20u

/** Stack of the task that does the work the retry timer asks for. */
#ifndef CONFIG_HQ_NODERED_WORKER_STACK_SIZE
#define CONFIG_HQ_NODERED_WORKER_STACK_SIZE 4096
#endif

/** Priority of that task: the one of the transport poll task. */
#define NODERED_WORKER_PRIORITY 5u

/** Retained topics a removed child clears. */
#define NODERED_CHILD_CLEARS 3u

/**
 * Length of one topic of the device namespace (`hq/v1/<site>/<id>/...`),
 * including the command result topic with maximum-length ids and command name.
 * Matches the topic bound of the MQTT transport.
 */
#define NODERED_TOPIC_MAX_LEN 256u

/** Room the envelope members around the caller's document take at most. */
#define NODERED_ENVELOPE_OVERHEAD_BYTES 128u

/**
 * Bound (including the NUL) of one state_payload document: the caller's
 * document (#HQ_INTEGRATION_STATE_MAX_BYTES) plus the members of the envelope
 * around it (`v`, `ts`, `failsafe`, `params`), but never more than the MQTT
 * client can publish (`MQTT_APP_MESSAGE_MAX_LEN`,
 * CONFIG_MQTT_APP_MESSAGE_MAX_LEN includes the NUL). A larger document would
 * always fail the publication on the wire, so publish_state() rejects it with
 * #HQ_INTEGRATION_ERR_INVALID_ARGUMENT and keeps the last valid state instead
 * of caching a document the reconnect could not republish.
 */
#if CONFIG_MQTT_APP_MESSAGE_MAX_LEN < \
	(HQ_INTEGRATION_STATE_MAX_BYTES + NODERED_ENVELOPE_OVERHEAD_BYTES)
#define NODERED_STATE_PAYLOAD_MAX_BYTES CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#else
#define NODERED_STATE_PAYLOAD_MAX_BYTES \
	(HQ_INTEGRATION_STATE_MAX_BYTES + NODERED_ENVELOPE_OVERHEAD_BYTES)
#endif

/** Bound of the contract revision (`HQ_CONTRACT_<ID>_REV`: 8 hex digits). */
#define NODERED_CONTRACT_REV_MAX_LEN 16u

/**
 * Command idempotency window: how many of the most recent command_id values
 * the bridge keeps together with their results (Kconfig
 * HQ_NODERED_COMMAND_WINDOW, default 16).
 */
#ifndef CONFIG_HQ_NODERED_COMMAND_WINDOW
#define CONFIG_HQ_NODERED_COMMAND_WINDOW 16
#endif
#define NODERED_COMMAND_WINDOW ((size_t)CONFIG_HQ_NODERED_COMMAND_WINDOW)

/**
 * Time a deferred command has to be completed before the bridge answers it
 * with `timeout` itself (Kconfig HQ_NODERED_DEFERRED_TIMEOUT_MS).
 */
#ifndef CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS
#define CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS 10000
#endif
#define NODERED_DEFERRED_TIMEOUT_MS \
	((uint32_t)CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS)

/**
 * Bound (without the NUL) of the command_id a record keeps inline. The
 * envelope bounds a command_id only by the size of the message it arrived in,
 * so a longer id is kept on the heap instead of leaving the window: every
 * command the bridge accepts must be recognised as a duplicate.
 */
#define NODERED_COMMAND_ID_MAX_LEN 64u

/**
 * Bound (including the NUL) of the handler answer kept in the window: the
 * handler writes into one #HQ_INTEGRATION_RESPONSE_MAX_BYTES buffer, so every
 * answer it can give fits.
 */
#define NODERED_COMMAND_RESPONSE_MAX_BYTES HQ_INTEGRATION_RESPONSE_MAX_BYTES

/** Bound of the `entities` array of the meta payload. */
#define NODERED_META_ENTITIES_MAX_BYTES 1024u

/** Bound (without NUL) of the event name of an event_payload. */
#define NODERED_EVENT_NAME_MAX_LEN HQ_INTEGRATION_COMMAND_NAME_MAX_LEN

/**
 * Bound (without NUL) of the `event_id` of an event_payload: 8 hex digits of
 * the boot id, a dash and the decimal sequence number.
 */
#define NODERED_EVENT_ID_MAX_LEN 32u

/**
 * Period of the periodic `health` document, in seconds (Kconfig
 * HQ_NODERED_HEALTH_PERIOD_S, default 30); 0 switches the publication off.
 */
#ifndef CONFIG_HQ_NODERED_HEALTH_PERIOD_S
#define CONFIG_HQ_NODERED_HEALTH_PERIOD_S 30
#endif

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

/**
 * Pending publications of one child. The transport command queue is bounded,
 * so a reconnect announcement of a gateway with several children can exceed
 * it; the documents that could not be queued stay flagged and are retried by
 * the next flush of pending work.
 */
enum nodered_child_pending {
	NODERED_CHILD_PENDING_META = 1u << 0,
	NODERED_CHILD_PENDING_AVAILABILITY = 1u << 1,
	NODERED_CHILD_PENDING_STATE = 1u << 2,
	/** Tombstone removal: `offline` before the retained topics are cleared. */
	NODERED_CHILD_PENDING_REMOVE_OFFLINE = 1u << 3,
	NODERED_CHILD_PENDING_CLEAR_META = 1u << 4,
	NODERED_CHILD_PENDING_CLEAR_AVAILABILITY = 1u << 5,
	NODERED_CHILD_PENDING_CLEAR_STATE = 1u << 6,
	/** Events the transport refused: kept whole, retried by the pump. */
	NODERED_CHILD_PENDING_EVENT = 1u << 7
};

/**
 * Events of one child the bounded transport queue refused, kept in order until
 * the transport accepts them. An event is not retained (they are not retained
 * messages), so the bridge would otherwise lose it; the document is kept
 * exactly as it was built, with its own `seq` and `event_id`, and the child
 * takes the sequence number only once the transport accepted it.
 *
 * The documents are built one at a time by an application call, so a bounded
 * burst is what a child can accumulate while the queue is full; the bound is
 * reported as a transport failure instead of dropping a document silently.
 */
#define NODERED_CHILD_PENDING_EVENTS_MAX 4u

typedef struct nodered_child_event {
	/** The event document, owned by the child (cJSON_free()). */
	char *document;
	/** Its sequence number, taken into `event_seq` once accepted. */
	uint32_t seq;
} nodered_child_event_t;

typedef struct nodered_child {
	bool used;
	/** The child is removed and waits for its retained cleanup to be queued. */
	bool removing;
	uint8_t pending;
	/** Clears of the removal that await their PUBACK, 0 when none. */
	mqtt_publish_ticket_t clear_tickets[NODERED_CHILD_CLEARS];
	/** Added over a removal that was not acknowledged yet: the retained
	 *  state of the removed child may still be on the broker. */
	bool stale_state;
	bool online;
	/** Was the persistent command subscription of the child registered?
	 *  Changed under the pump and the state lock. */
	bool command_subscribed;
	uint32_t event_seq;
	/** Refused events of this child, oldest at `pending_event_head`. */
	nodered_child_event_t pending_events[NODERED_CHILD_PENDING_EVENTS_MAX];
	size_t pending_event_head;
	size_t pending_event_count;
	char id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char device_type[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char contract_rev[NODERED_CONTRACT_REV_MAX_LEN + 1u];
	char fw_version[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char meta_entities_json[NODERED_META_ENTITIES_MAX_BYTES];
	bool unsupported;
	bool revision_mismatch;
	char last_state[NODERED_STATE_PAYLOAD_MAX_BYTES];
} nodered_child_t;

/** Free the pending event documents of @p child and forget them.
 *  The caller holds the pump lock. */
static void discard_child_pending_events(nodered_child_t *child)
{
	for (size_t index = 0; index < NODERED_CHILD_PENDING_EVENTS_MAX;
	     index++) {
		if (child->pending_events[index].document != NULL) {
			cJSON_free(child->pending_events[index].document);
			child->pending_events[index].document = NULL;
		}
		child->pending_events[index].seq = 0u;
	}
	child->pending_event_head = 0u;
	child->pending_event_count = 0u;
	child->pending &= (uint8_t)~NODERED_CHILD_PENDING_EVENT;
}

typedef struct nodered_integration_state {
	bool initialized;
	bool mqtt_started;
	bool connected;
	/** Has the meta document of this session been published? Defines READY. */
	bool meta_published;
	int32_t last_error;
	uint32_t published_states;
	uint32_t received_commands;
	char endpoint[HQ_INTEGRATION_ENDPOINT_MAX_LEN + 1u];
	char integration_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char credential[HQ_INTEGRATION_CREDENTIAL_MAX_LEN + 1u];
	char device_name[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char site_id[HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	char device_type[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	char contract_rev[NODERED_CONTRACT_REV_MAX_LEN + 1u];
	char fw_version[HQ_INTEGRATION_NAME_MAX_LEN + 1u];
	/** `entities` array of the meta payload, as the application passed it. */
	char meta_entities_json[NODERED_META_ENTITIES_MAX_BYTES];
	char room_id[HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	char meta_topic[NODERED_TOPIC_MAX_LEN];
	char availability_topic[NODERED_TOPIC_MAX_LEN];
	char state_topic[NODERED_TOPIC_MAX_LEN];
	char event_topic[NODERED_TOPIC_MAX_LEN];
	char health_topic[NODERED_TOPIC_MAX_LEN];
	/**
	 * Identity of this boot of the device: a random number drawn at
	 * hq_integration_init(). It is the first half of the `event_id` of every
	 * event, so an event of the previous boot is not de-duplicated as this
	 * one. The uptime would not do: it repeats from boot to boot.
	 */
	uint32_t boot_id;
	/** Sequence number of the last event published (monotonic per boot). */
	uint32_t event_seq;
	/** Broker sessions established since init(): defines `reconnects`. */
	uint32_t connects;
	/** Filter of the device command subscription. */
	char command_filter[NODERED_TOPIC_MAX_LEN];
	/** Was the persistent command subscription registered? */
	bool command_subscribed;
	hq_integration_command_fn_t command_handler;
	void *command_user_data;
	hq_integration_child_command_fn_t child_handler;
	void *child_user_data;
	nodered_child_t children[HQ_INTEGRATION_CHILDREN_MAX];
	/** Announcement documents of the gateway waiting for transport room. */
	bool pending_gateway_meta;
	bool pending_gateway_availability;
	bool pending_gateway_state;
	/** Topic of the game-controller heartbeat, empty without room_id. */
	char heartbeat_topic[NODERED_TOPIC_MAX_LEN];
	/** Was the persistent heartbeat subscription registered? */
	bool heartbeat_subscribed;
	hq_integration_heartbeat_fn_t
		heartbeat_handlers[HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX];
	void *heartbeat_user_data[HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX];
	/**
	 * The state document of the last publish_state(), published again on
	 * every connect so a consumer that missed it rebuilds its view.
	 */
	char last_state[NODERED_STATE_PAYLOAD_MAX_BYTES];
	/** Was a controller heartbeat consumed in this session? Defines whether
	 *  the wall clock exists and `expires_at` can be checked. */
	bool clock_valid;
	/** `ts` of the last controller heartbeat, milliseconds since the epoch. */
	uint64_t clock_ts_ms;
	/** Uptime at which that heartbeat arrived. */
	uint32_t clock_uptime_ms;
} nodered_integration_state_t;

static nodered_integration_state_t s_integration;

/**
 * Lock of the session state shared between the thread that drives the
 * integration and the callbacks of the transport: the connection state, the
 * wall clock and the last error. It is taken for the snapshot a document is
 * built from and never held across a transport call, so a slow publication
 * on one thread cannot block the other.
 *
 * Created by the first hq_integration_init() and kept for the lifetime of the
 * component: it is never deleted, because a callback can be preempted between
 * the s_state_lock_created check of state_lock() and osal_mutex_take(), and a
 * shutdown that ran to completion in between must not free the handle the
 * resumed callback takes. Until the first init() the helpers are no-ops,
 * which is what the calls made before it and in the unit tests rely on.
 */
static osal_mutex_id_t s_state_lock;
static bool s_state_lock_created;

static void state_lock(void)
{
	if (s_state_lock_created) {
		(void)osal_mutex_take(s_state_lock);
	}
}

static void state_unlock(void)
{
	if (s_state_lock_created) {
		(void)osal_mutex_give(s_state_lock);
	}
}

/**
 * Lock that owns the child table and its flush state and serializes the
 * pending pump with every call that feeds it: an API call, the connect
 * callback, the retry timer or a command dispatch. A child pointer is never
 * dereferenced without it from the first lookup to the last use, and every
 * mutation of the table (add, remove, slot reuse, online flag, pending
 * checklist, handler registration) holds it across the whole operation. It is
 * held across transport calls, which never block: the bounded command queue
 * refuses a publication instead, and command callbacks must neither block nor
 * re-enter the integration API (see hq_integration_command_fn_t).
 *
 * Created with the state lock and kept for the lifetime of the component for
 * the same reason (a callback preempted on its way into the lock).
 */
static osal_mutex_id_t s_pump_lock;
static bool s_pump_lock_created;

static void pump_lock(void)
{
	if (s_pump_lock_created) {
		(void)osal_mutex_take(s_pump_lock);
	}
}

static void pump_unlock(void)
{
	if (s_pump_lock_created) {
		(void)osal_mutex_give(s_pump_lock);
	}
}

/**
 * Lock of the gateway event sequence: an event is numbered, published and its
 * number committed in one piece, so two threads never publish the same `seq`.
 * It is a lock of its own because an event may be published while the pump
 * lock is held (a command handler). Order: event lock, then state lock.
 *
 * Created and kept like the state lock.
 */
static osal_mutex_id_t s_event_lock;
static bool s_event_lock_created;

static void event_lock(void)
{
	if (s_event_lock_created) {
		(void)osal_mutex_take(s_event_lock);
	}
}

static void event_unlock(void)
{
	if (s_event_lock_created) {
		(void)osal_mutex_give(s_event_lock);
	}
}

/**
 * Lock held while the heartbeat listeners are called. Removing a listener
 * takes it once after the table was updated, so the removal returns only when
 * no call of that listener is running. The table itself is guarded by the
 * state lock, which is never held across a call of a listener.
 *
 * Created and kept like the state lock.
 */
static osal_mutex_id_t s_heartbeat_lock;
static bool s_heartbeat_lock_created;
/** Is this thread inside a heartbeat listener (which holds the lock)? */
static __thread bool s_in_heartbeat_dispatch;

static void heartbeat_lock(void)
{
	if (s_heartbeat_lock_created) {
		(void)osal_mutex_take(s_heartbeat_lock);
	}
}

static void heartbeat_unlock(void)
{
	if (s_heartbeat_lock_created) {
		(void)osal_mutex_give(s_heartbeat_lock);
	}
}

/**
 * Wait until the listener calls in flight returned. A listener that removes a
 * listener does not wait: it would wait for itself.
 */
static void wait_for_heartbeat_dispatch(void)
{
	if (!s_in_heartbeat_dispatch) {
		heartbeat_lock();
		heartbeat_unlock();
	}
}

/** Note the result of the last call of the integration (locked: the
 *  transport callbacks report on their own thread). */
static void set_last_error(int32_t error)
{
	state_lock();
	s_integration.last_error = error;
	state_unlock();
}

/**
 * Result the device answered for one command of the idempotency window (see
 * publish_command_outcome()). A duplicate delivery is answered from here.
 */
typedef enum nodered_command_outcome {
	NODERED_COMMAND_OUTCOME_OK = 0,
	NODERED_COMMAND_OUTCOME_REJECTED,
	/** The answer of the handler is not a JSON document. */
	NODERED_COMMAND_OUTCOME_ERROR,
	/** The command arrived after its `expires_at`. */
	NODERED_COMMAND_OUTCOME_EXPIRED,
	/** No memory was available to keep a deferred command context. */
	NODERED_COMMAND_OUTCOME_NO_RESOURCE,
	/** No handler is registered for the command, or it did not handle it. */
	NODERED_COMMAND_OUTCOME_UNKNOWN_COMMAND,
	/** The deferred command was not completed in time. */
	NODERED_COMMAND_OUTCOME_TIMEOUT
} nodered_command_outcome_t;

typedef struct nodered_command_record {
	bool used;
	nodered_command_outcome_t outcome;
	/** Device (gateway or child) the command was addressed to. */
	char device_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	/** The command_id when it fits #NODERED_COMMAND_ID_MAX_LEN. */
	char command_id[NODERED_COMMAND_ID_MAX_LEN + 1u];
	/** The command_id of a longer id, owned by the record, NULL otherwise. */
	char *long_command_id;
	/** Answer of the handler as it wrote it, "" when it gave none. */
	char response[NODERED_COMMAND_RESPONSE_MAX_BYTES];
} nodered_command_record_t;

/**
 * The last #NODERED_COMMAND_WINDOW commands of the session, as a ring: the
 * window survives a reconnect (a redelivery can follow one) and is cleared by
 * a new session.
 */
static nodered_command_record_t s_command_window[NODERED_COMMAND_WINDOW];
/** Slot of the oldest command: the next one stored overwrites it. */
static size_t s_command_window_next;

/** The command_id a record keeps, inline or on the heap. */
static const char *record_command_id(const nodered_command_record_t *record)
{
	return record->long_command_id != NULL ? record->long_command_id :
						 record->command_id;
}

/** Release the slot @p index of the window and mark it unused. */
static void command_window_forget(size_t index)
{
	nodered_command_record_t *record = &s_command_window[index];

	free(record->long_command_id);
	memset(record, 0, sizeof(*record));
}

/** A command whose handler returned DEFERRED, including its result envelope. */
typedef struct nodered_pending_command {
	struct nodered_pending_command *next;
	/** Value of the `defer_token` the handler was given. */
	uintptr_t token;
	/** Uptime at which the command was deferred. */
	uint32_t deferred_ms;
	const char *device_id;
	const char *name;
	const char *corr_id;
	const char *command_id;
	/** A completion that could not be sent yet, see hold_completion(). */
	bool held;
	nodered_command_outcome_t held_outcome;
	char held_response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	char storage[];
} nodered_pending_command_t;

/* The pump lock owns this list. */
static nodered_pending_command_t *s_pending_commands;

/**
 * Token of the last command handed out for deferral. A token is a number that
 * is never reused, not the address of its entry: the entry of a timed out
 * command is released, and a late completion must not match the command that
 * gets the same memory. It outlives the session for the same reason.
 */
static uintptr_t s_last_defer_token;

static void expire_pending_commands_locked(uintptr_t repeated_token);

static nodered_pending_command_t *pending_command_new(const char *device_id,
						      const char *name,
						      const char *corr_id,
						      const char *command_id)
{
	const char *values[] = { device_id, name, corr_id, command_id };
	nodered_pending_command_t *pending;
	char *output;
	size_t size = sizeof(*pending);
	size_t index;

	if (device_id == NULL || name == NULL || corr_id == NULL ||
	    command_id == NULL) {
		return NULL;
	}
	for (index = 0; index < sizeof(values) / sizeof(values[0]); index++) {
		size_t length = strlen(values[index]) + 1u;

		if (length > SIZE_MAX - size) {
			return NULL;
		}
		size += length;
	}
	pending = malloc(size);
	if (pending == NULL) {
		return NULL;
	}
	pending->next = NULL;
	if (++s_last_defer_token == 0u) {
		s_last_defer_token = 1u;
	}
	pending->token = s_last_defer_token;
	pending->deferred_ms = 0u;
	pending->held = false;
	output = pending->storage;
	for (index = 0; index < sizeof(values) / sizeof(values[0]); index++) {
		size_t length = strlen(values[index]) + 1u;
		const char **destination =
			index == 0u ? &pending->device_id :
			index == 1u ? &pending->name :
			index == 2u ? &pending->corr_id : &pending->command_id;

		memcpy(output, values[index], length);
		*destination = output;
		output += length;
	}
	return pending;
}

static nodered_pending_command_t *
pending_command_find_id(const char *device_id, const char *command_id)
{
	nodered_pending_command_t *pending = s_pending_commands;

	while (pending != NULL) {
		if (strcmp(pending->device_id, device_id) == 0 &&
		    strcmp(pending->command_id, command_id) == 0) {
			return pending;
		}
		pending = pending->next;
	}
	return NULL;
}

static void discard_pending_commands(void)
{
	nodered_pending_command_t *pending = s_pending_commands;

	while (pending != NULL) {
		nodered_pending_command_t *next = pending->next;

		free(pending);
		pending = next;
	}
	s_pending_commands = NULL;
}

/**
 * Monotonic clock behind the uptime of the device and its wall clock. A test
 * replaces it with nodered_integration_set_uptime_source(); it lives outside
 * s_integration so it is not cleared with the state of a session.
 */
static uint32_t (*s_uptime_source)(void) = osal_task_get_time_ms;

/**
 * A random number of the platform: the hardware generator on ESP-IDF, the
 * kernel on POSIX. When the kernel has none to give yet, the boot id is made
 * of the time instead of blocking init().
 */
static uint32_t platform_random_u32(void)
{
#ifdef ESP_PLATFORM
	return esp_random();
#else
	uint32_t value = 0u;

	if (getrandom(&value, sizeof(value), GRND_NONBLOCK) !=
	    (ssize_t)sizeof(value)) {
		osal_log_warning("[nodered] no random number, using the time");
		value = (uint32_t)time(NULL) ^ osal_task_get_time_ms();
	}
	return value;
#endif
}

/** Source of the boot id; a test replaces it with
 *  nodered_integration_set_random_source(). */
static uint32_t (*s_random_source)(void) = platform_random_u32;

/**
 * Free heap as the platform reports it: osal_task_get_free_heap_bytes() on a
 * platform that accounts its heap (ESP-IDF), nothing on the host build, where
 * the capability answers OSAL_ERR_NOT_IMPLEMENTED. A test replaces the source
 * with nodered_integration_set_free_heap_source(); it lives outside
 * s_integration like the uptime source.
 */
static bool platform_free_heap_bytes(uint32_t *out_bytes)
{
	size_t bytes = 0;

	if (osal_task_get_free_heap_bytes(&bytes) != OSAL_SUCCESS) {
		return false;
	}
	*out_bytes = bytes > (size_t)UINT32_MAX ? UINT32_MAX : (uint32_t)bytes;
	return true;
}

static bool (*s_free_heap_source)(uint32_t *out_bytes) =
	platform_free_heap_bytes;

/**
 * Period of the periodic health document in seconds, from Kconfig
 * (HQ_NODERED_HEALTH_PERIOD_S). A test shortens it with
 * nodered_integration_set_health_period_s() before hq_integration_init().
 */
static uint32_t s_health_period_s = CONFIG_HQ_NODERED_HEALTH_PERIOD_S;

/** The OSAL timer of the health document, when one was allocated.
 *
 * Allocation and start are separate states: a timer whose start failed is
 * still allocated (and holds a bounded ESP timer slot) until its deletion
 * completes. Only a delete that returned OSAL_SUCCESS clears the handle and
 * the flags; a failed delete keeps them so a later deinit names the same
 * timer. */
static osal_timer_id_t s_health_timer;
static bool s_health_timer_allocated;
static bool s_health_timer_started;

/** Test-only sources of the health timer calls (default OSAL functions). */
static osal_status_t (*s_health_timer_start_source)(osal_timer_id_t,
						    uint32_t) =
	osal_timer_start;
static osal_status_t (*s_health_timer_delete_source)(osal_timer_id_t,
						     uint32_t) =
	osal_timer_delete;

/**
 * The periodic timer that retries the announcements the bounded transport
 * command queue refused (NODERED_PENDING_RETRY_PERIOD_MS).
 *
 * It is allocated and started by hq_integration_init() and deleted by
 * hq_integration_deinit(); nothing starts or stops it anywhere else, so no
 * arming races the creation and no callback queues a command for a handle a
 * concurrent delete may already be destroying. A platform without a free
 * timer slot (the bounded ESP timer table is full) runs without it: the
 * API-call flush of flush_pending_announcements() stays the only retry then.
 */
static osal_timer_id_t s_pending_retry_timer;
static bool s_pending_retry_timer_allocated;
/* The worker the retry timer wakes, and its handshakes. */
static osal_task_id_t s_pending_retry_task;
static bool s_pending_retry_worker_running;
static osal_bin_sem_id_t s_pending_retry_signal;
static osal_bin_sem_id_t s_pending_retry_exited;
static atomic_bool s_pending_retry_stop;

/**
 * Scratch of the command being dispatched. The buffers are static because they
 * are transport-sized: the transport delivers one message at a time from its
 * poll context, so a single buffer is enough and the poll task stack does not
 * carry a message-sized frame.
 */
static char s_command_payload[NODERED_COMMAND_PAYLOAD_MAX_BYTES];
static char s_command_corr_id[NODERED_CORR_ID_MAX_LEN + 1u];
static char s_heartbeat_payload[NODERED_COMMAND_PAYLOAD_MAX_BYTES];

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool copy_string(char *destination, size_t capacity, const char *source)
{
	size_t length;

	if (source == NULL) {
		destination[0] = '\0';
		return true;
	}

	length = strlen(source);
	if (length >= capacity) {
		return false;
	}
	memcpy(destination, source, length + 1u);
	return true;
}

static bool is_blank(const char *value)
{
	return value == NULL || value[0] == '\0';
}

static void reset_state(void)
{
	discard_pending_commands();
	/* The pending event documents of the children are allocated: the session
	 * ends with them. */
	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		discard_child_pending_events(&s_integration.children[index]);
	}
	memset(&s_integration, 0, sizeof(s_integration));
	for (size_t index = 0; index < NODERED_COMMAND_WINDOW; index++) {
		command_window_forget(index);
	}
	s_command_window_next = 0u;
}

/**
 * Uptime of the device in milliseconds, from the injected clock
 * (nodered_integration_set_uptime_source()).
 */
static uint32_t uptime_ms(void)
{
	return s_uptime_source();
}

/**
 * The wall-clock state of the session as one consistent read: the callback that
 * consumes a controller heartbeat writes it from the poll thread of the
 * transport, so every reader copies it under the state lock before it computes
 * anything from it (a torn 64-bit `ts` would be a valid-looking but wrong
 * clock on a 32-bit target).
 */
typedef struct nodered_clock_snapshot {
	/** Uptime the snapshot was taken at. */
	uint32_t now_ms;
	/** Was a controller heartbeat consumed in this session? */
	bool valid;
	/** `ts` of the last controller heartbeat, milliseconds since the epoch. */
	uint64_t ts_ms;
	/** Uptime at which that heartbeat arrived. */
	uint32_t heartbeat_uptime_ms;
} nodered_clock_snapshot_t;

/**
 * Copy the wall-clock state of the session under the state lock.
 *
 * `now_ms` is sampled under the same lock: the heartbeat that moves the state
 * is written under it too, so a snapshot taken beside a heartbeat in flight
 * pairs the uptime with the heartbeat state of one point in time. A `now_ms`
 * sampled before the lock could be older than the `heartbeat_uptime_ms` it is
 * copied with, and their difference - the uptime elapsed since the heartbeat -
 * would wrap and invent nearly 2^32 ms of wall clock.
 */
static void take_clock_snapshot(nodered_clock_snapshot_t *out)
{
	state_lock();
	out->now_ms = uptime_ms();
	out->valid = s_integration.clock_valid;
	out->ts_ms = s_integration.clock_ts_ms;
	out->heartbeat_uptime_ms = s_integration.clock_uptime_ms;
	state_unlock();
}

/**
 * The clock a clock snapshot describes: the wall clock of the contract — the
 * `ts` of the last controller heartbeat plus the uptime elapsed since it
 * arrived — once a heartbeat was consumed, the uptime of the device before
 * it. The difference of two uptimes is the arithmetic
 * osal_task_get_time_ms() is defined for, so the 32-bit wrap of the monotonic
 * clock neither loses nor invents time.
 */
static uint64_t snapshot_clock_ms(const nodered_clock_snapshot_t *snapshot)
{
	if (!snapshot->valid) {
		return (uint64_t)snapshot->now_ms;
	}
	return snapshot->ts_ms +
	       (uint64_t)(snapshot->now_ms - snapshot->heartbeat_uptime_ms);
}

/**
 * Clock of the documents the device publishes: the wall clock once a
 * controller heartbeat has been seen, the uptime of the device before it.
 *
 * Event, state and command-result publications run in the caller's context
 * and share the clock with the heartbeat callback of the poll thread, so the
 * read goes through a snapshot under the state lock.
 */
static uint64_t device_clock_ms(void)
{
	nodered_clock_snapshot_t clock;

	take_clock_snapshot(&clock);
	return snapshot_clock_ms(&clock);
}

/**
 * Note the `ts` of a game-controller heartbeat: from here on the device has a
 * wall clock and checks the `expires_at` of a command (see the file header).
 *
 * The component exports no header of its own, so the function is declared
 * where it is used: the heartbeat subscription of this component, and the unit
 * tests, which have no broker to receive a heartbeat from.
 */
void nodered_integration_note_controller_heartbeat(uint64_t ts_ms)
{
	uint32_t now_ms = uptime_ms();

	state_lock();
	s_integration.clock_ts_ms = ts_ms;
	s_integration.clock_uptime_ms = now_ms;
	s_integration.clock_valid = true;
	state_unlock();
}

/**
 * Replace the monotonic clock the uptime and the wall clock are read from
 * (NULL restores osal_task_get_time_ms()).
 *
 * Only tests use it: they need the elapsed uptime of a command's expiry to be
 * a value they chose, not the time the test took to run.
 */
void nodered_integration_set_uptime_source(uint32_t (*source)(void))
{
	s_uptime_source = source != NULL ? source : osal_task_get_time_ms;
}

/**
 * Replace the random source of the boot id (NULL restores the source of the
 * platform). Only tests use it: they need an `event_id` they can predict.
 */
void nodered_integration_set_random_source(uint32_t (*source)(void))
{
	s_random_source = source != NULL ? source : platform_random_u32;
}

/**
 * Is @p value usable as the `site_id` or the `device_id` of a topic?
 *
 * The identifier of a device is `<prefix>-<hex of the base MAC>` and a site id
 * is a room or installation name, so lower-case letters, digits, `_` and `-`
 * are the whole alphabet; anything else (a `/`, a wildcard, a space) would
 * change the meaning of the topic it is pasted into.
 */
static bool topic_id_is_valid(const char *value)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}

	length = strlen(value);
	for (size_t i = 0; i < length; i++) {
		char c = value[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-')) {
			return false;
		}
	}

	return true;
}

/**
 * Is @p value an identifier of the contract alphabet (`[a-z][a-z0-9_]*`, at
 * most @p max_len characters)?
 *
 * Entity instance ids and event names reach the broker inside a document, and
 * the catalogue of the Node-RED package keys its entity types and their events
 * by that alphabet, so a value outside it names nothing a consumer can look
 * up.
 */
static bool identifier_is_valid(const char *value, size_t max_len)
{
	size_t length;

	if (is_blank(value)) {
		return false;
	}

	length = strlen(value);
	if (length > max_len || value[0] < 'a' || value[0] > 'z') {
		return false;
	}
	for (size_t i = 0; i < length; i++) {
		char c = value[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		      c == '_')) {
			return false;
		}
	}

	return true;
}

/**
 * Is the endpoint a URI this integration can use?
 *
 * The bridge speaks the plaintext MQTT session of the POC (local broker, no
 * per-device certificates). A TLS endpoint is refused during init instead of
 * being negotiated without verification.
 */
static bool endpoint_is_supported(const char *endpoint)
{
	return strncmp(endpoint, "mqtt://", strlen("mqtt://")) == 0;
}

/** Does the configuration carry TLS material at all? */
static bool tls_material_given(const hq_integration_config_t *config)
{
	return !is_blank(config->ca_path) ||
	       !is_blank(config->client_cert_path) ||
	       !is_blank(config->client_key_path);
}

/**
 * Is the `entities` member of the meta payload a JSON array?
 *
 * The member is optional (an empty array is published when it is absent), but a
 * document that is not an array would put a member into the payload that the
 * contract of `meta_payload` does not allow.
 */
static bool meta_entities_are_valid(const char *json)
{
	cJSON *entities;
	bool valid;

	if (is_blank(json)) {
		return true;
	}

	entities = cJSON_ParseWithOpts(json, NULL, true);
	valid = entities != NULL && cJSON_IsArray(entities);
	cJSON_Delete(entities);

	return valid;
}

/** Build the three topics of the device namespace from site and device id. */
static bool build_topics(void)
{
	int written;

	written = snprintf(s_integration.meta_topic,
			   sizeof(s_integration.meta_topic), "hq/v1/%s/%s/meta",
			   s_integration.site_id, s_integration.integration_id);
	if (written < 0 || (size_t)written >= sizeof(s_integration.meta_topic)) {
		return false;
	}

	written = snprintf(s_integration.availability_topic,
			   sizeof(s_integration.availability_topic),
			   "hq/v1/%s/%s/availability", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 ||
	    (size_t)written >= sizeof(s_integration.availability_topic)) {
		return false;
	}

	written = snprintf(s_integration.state_topic,
			   sizeof(s_integration.state_topic),
			   "hq/v1/%s/%s/state", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 || (size_t)written >= sizeof(s_integration.state_topic)) {
		return false;
	}

	written = snprintf(s_integration.command_filter,
			   sizeof(s_integration.command_filter),
			   "hq/v1/%s/%s/cmd/+", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 ||
	    (size_t)written >= sizeof(s_integration.command_filter)) {
		return false;
	}

	written = snprintf(s_integration.event_topic,
			   sizeof(s_integration.event_topic),
			   "hq/v1/%s/%s/event", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 ||
	    (size_t)written >= sizeof(s_integration.event_topic)) {
		return false;
	}

	written = snprintf(s_integration.health_topic,
			   sizeof(s_integration.health_topic),
			   "hq/v1/%s/%s/health", s_integration.site_id,
			   s_integration.integration_id);
	if (written < 0 ||
	    (size_t)written >= sizeof(s_integration.health_topic)) {
		return false;
	}

	if (s_integration.room_id[0] != '\0') {
		written = snprintf(s_integration.heartbeat_topic,
				   sizeof(s_integration.heartbeat_topic),
				   "hq/v1/%s/%s/gm/heartbeat",
				   s_integration.site_id,
				   s_integration.room_id);
		if (written < 0 ||
		    (size_t)written >= sizeof(s_integration.heartbeat_topic)) {
			return false;
		}
	}

	return true;
}

/**
 * Configure the broker session of a plaintext endpoint: the integration id is
 * the MQTT client id; with a credential it is also the user name and the
 * credential is the password. A blank credential selects an unauthenticated
 * session (both user name and password stay empty).
 */
static bool configure_transport(void)
{
	/* The bridge is not the verified owner of the session, so it closes any
	 * snapshot/gate a previous apply (another integration, a product) left
	 * behind: a stale fail-closed gate must not block this session's own
	 * apply-config path. */
	mqtt_config_invalidate_verified();
	mqtt_config_init();
	return mqtt_config_set_string(s_integration.endpoint,
				      MQTT_CONFIG_VALUE_ADDRESS) &&
	       mqtt_config_set_string(s_integration.integration_id,
				      MQTT_CONFIG_VALUE_CLIENT_ID) &&
	       mqtt_config_set_string(
		       is_blank(s_integration.credential) ?
			       "" :
			       s_integration.integration_id,
		       MQTT_CONFIG_VALUE_USERNAME) &&
	       mqtt_config_set_string(
		       is_blank(s_integration.credential) ?
			       "" :
			       s_integration.credential,
		       MQTT_CONFIG_VALUE_PASSWORD) &&
	       mqtt_config_set_bool(false, MQTT_CONFIG_VALUE_SSL);
}

/* ------------------------------------------------------------------------- */
/* Publications                                                              */
/* ------------------------------------------------------------------------- */

/** Publish @p payload on @p topic as the retained message of the topic. */
static bool publish_retained(const char *topic, const char *payload)
{
	if (!mqtt_app_publish(topic, payload, NODERED_PUBLISH_QOS, true)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		return false;
	}

	return true;
}

/**
 * Publish the availability message of the device (contract
 * `device_availability`: "online" / "offline").
 *
 * The connection is read under the state lock: the transport reports it from
 * its own thread.
 */
static bool publish_availability(const char *message)
{
	bool connected;

	state_lock();
	connected = s_integration.connected;
	state_unlock();

	if (!connected || s_integration.availability_topic[0] == '\0') {
		return false;
	}

	if (!mqtt_app_publish(s_integration.availability_topic, message,
			      NODERED_PUBLISH_QOS, true)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		return false;
	}
	return true;
}

/**
 * Register the broker last will of the device availability topic.
 *
 * The will is a CONNECT property, so it is registered before the transport
 * starts the session; the platform keeps the registration across connects, so
 * every reconnect of this device carries it. It is the unclean half of the
 * availability contract: the broker publishes `offline` (retained, at the QoS
 * of every other availability publication) when the session ends without an
 * MQTT DISCONNECT, which a power cut, a panic or an RF loss never sends.
 *
 * A clean shutdown still publishes `offline` itself, because the DISCONNECT the
 * transport sends suppresses the will (see hq_integration_deinit()).
 *
 * @return true when the platform accepted the will.
 */
static bool register_availability_will(void)
{
	mqtt_will_t will;

	if (s_integration.availability_topic[0] == '\0') {
		return false;
	}

	memset(&will, 0, sizeof(will));
	will.topic = s_integration.availability_topic;
	will.payload = NODERED_AVAILABILITY_OFFLINE;
	will.qos = NODERED_PUBLISH_QOS;
	will.retain = true;

	if (!mqtt_app_set_will(&will)) {
		osal_log_warning("[nodered] availability last will rejected");
		return false;
	}

	osal_log_info("[nodered] availability last will %s -> %s", will.topic,
		      will.payload);
	return true;
}

/**
 * Build the `meta` document of one device variant.
 *
 * `meta` describes the device contract, not its run time, so it carries no
 * timestamp and is the same document on every connect. @p via is the gateway
 * id of a child device and is left out when NULL or empty (the gateway talks
 * to the broker itself).
 *
 * @param[out] out_payload Heap string of the document; the caller releases it
 *                         with cJSON_free().
 *
 * @return true when the document was built.
 */
static bool build_meta_document(const char *device_type,
				const char *contract_rev, const char *fw_version,
				const char *name, const char *via,
				const char *entities_json, bool unsupported,
				bool revision_mismatch,
				char **out_payload)
{
	cJSON *root;
	cJSON *entities;
	char *printed;

	root = cJSON_CreateObject();
	if (root == NULL) {
		return false;
	}

	(void)cJSON_AddNumberToObject(root, "v", 1);
	(void)cJSON_AddStringToObject(root, "device_type", device_type);
	(void)cJSON_AddStringToObject(root, "contract_rev", contract_rev);
	(void)cJSON_AddStringToObject(root, "fw_version", fw_version);
	(void)cJSON_AddStringToObject(root, "name", name);
	if (!is_blank(via)) {
		(void)cJSON_AddStringToObject(root, "via", via);
	}
	if (unsupported) {
		(void)cJSON_AddBoolToObject(root, "unsupported", true);
	}
	if (revision_mismatch) {
		(void)cJSON_AddBoolToObject(root, "revision_mismatch", true);
	}

	entities = !is_blank(entities_json) ?
			   cJSON_ParseWithOpts(entities_json, NULL, true) :
			   cJSON_CreateArray();
	if (entities == NULL) {
		cJSON_Delete(root);
		return false;
	}
	if (cJSON_AddItemToObject(root, "entities", entities) == 0) {
		cJSON_Delete(entities);
		cJSON_Delete(root);
		return false;
	}

	printed = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (printed == NULL) {
		return false;
	}

	*out_payload = printed;
	return true;
}

static bool build_meta_payload(char **out_payload)
{
	return build_meta_document(s_integration.device_type,
				   s_integration.contract_rev,
				   s_integration.fw_version,
				   s_integration.device_name, NULL,
				   s_integration.meta_entities_json, false, false,
				   out_payload);
}

/**
 * Wrap the entity states @p state_json into the state_payload envelope.
 *
 * The caller's document is the `entities` object of the envelope; its reserved
 * device-wide members are lifted out (see the file header).
 *
 * @param[in]  state_json Entity states of the device, a JSON object.
 * @param[out] out        Buffer that receives the envelope.
 * @param[in]  capacity   Size of @p out.
 *
 * @return #HQ_INTEGRATION_OK, #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for a
 *         document that is not a JSON object, for a malformed device-wide
 *         member or for a document that does not fit @p capacity, or
 *         #HQ_INTEGRATION_ERR_NO_RESOURCE when no memory was available.
 */
static hq_integration_result_t build_state_payload(const char *state_json,
						   char *out, size_t capacity)
{
	cJSON *entities;
	cJSON *envelope = NULL;
	cJSON *failsafe;
	cJSON *params = NULL;
	cJSON *rejected = NULL;
	cJSON *oversize = NULL;
	char *printed = NULL;
	bool failsafe_value = false;
	hq_integration_result_t result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;

	entities = cJSON_ParseWithOpts(state_json, NULL, true);
	if (entities == NULL || !cJSON_IsObject(entities)) {
		cJSON_Delete(entities);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	failsafe = cJSON_DetachItemFromObjectCaseSensitive(entities,
							   "failsafe");
	if (failsafe != NULL) {
		if (!cJSON_IsBool(failsafe)) {
			cJSON_Delete(failsafe);
			goto done;
		}
		failsafe_value = cJSON_IsTrue(failsafe);
		cJSON_Delete(failsafe);
	}

	params = cJSON_DetachItemFromObjectCaseSensitive(entities, "params");
	if (params != NULL && !cJSON_IsObject(params)) {
		goto done;
	}
	rejected = cJSON_DetachItemFromObjectCaseSensitive(entities,
							   "rejected_nodes");
	oversize = cJSON_DetachItemFromObjectCaseSensitive(
		entities, "oversize_state_nodes");
	if ((rejected != NULL && !cJSON_IsArray(rejected)) ||
	    (oversize != NULL && !cJSON_IsNumber(oversize))) {
		goto done;
	}

	envelope = cJSON_CreateObject();
	if (envelope == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}

	(void)cJSON_AddNumberToObject(envelope, "v", 1);
	(void)cJSON_AddNumberToObject(envelope, "ts",
				      (double)device_clock_ms());
	(void)cJSON_AddBoolToObject(envelope, "failsafe", failsafe_value);
	if (cJSON_AddItemToObject(envelope, "entities", entities) == 0) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	entities = NULL; /* the envelope owns it now. */
	if (params != NULL &&
	    cJSON_AddItemToObject(envelope, "params", params) == 0) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	params = NULL; /* the envelope owns it now. */
	if (rejected != NULL &&
	    cJSON_AddItemToObject(envelope, "rejected_nodes", rejected) == 0) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	rejected = NULL;
	if (oversize != NULL &&
	    cJSON_AddItemToObject(envelope, "oversize_state_nodes",
				  oversize) == 0) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	oversize = NULL;

	printed = cJSON_PrintUnformatted(envelope);
	if (printed == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}

	/* The size is checked before anything is written, so a document that does
	 * not fit cannot overwrite the last state the device published. */
	if (strlen(printed) >= capacity) {
		result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		goto done;
	}
	memcpy(out, printed, strlen(printed) + 1u);

	result = HQ_INTEGRATION_OK;

done:
	cJSON_Delete(params);
	cJSON_Delete(rejected);
	cJSON_Delete(oversize);
	cJSON_Delete(envelope);
	cJSON_Delete(entities);
	cJSON_free(printed);
	return result;
}

/* ------------------------------------------------------------------------- */
/* Child devices                                                             */
/* ------------------------------------------------------------------------- */

static bool integration_is_connected(void)
{
	bool connected;

	state_lock();
	connected = s_integration.connected;
	state_unlock();
	return connected;
}

/** Child slot with @p device_id, including a pending-removal tombstone.
 *  The caller holds the pump lock and keeps it until the last dereference. */
static nodered_child_t *find_child_slot(const char *device_id)
{
	if (is_blank(device_id)) {
		return NULL;
	}

	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		if (s_integration.children[index].used &&
		    strcmp(s_integration.children[index].id, device_id) == 0) {
			return &s_integration.children[index];
		}
	}

	return NULL;
}

/** Active child with @p device_id; a removed tombstone is no longer a child.
 *  The caller holds the pump lock and keeps it until the last dereference. */
static nodered_child_t *find_child(const char *device_id)
{
	nodered_child_t *child = find_child_slot(device_id);

	return (child != NULL && !child->removing) ? child : NULL;
}

/** Build one topic of the namespace of @p child_id: `.../<channel>`. */
static bool build_child_topic(const char *child_id, const char *channel,
			      char *out, size_t capacity)
{
	int written;

	if (is_blank(child_id) || is_blank(channel) || out == NULL ||
	    capacity == 0u) {
		return false;
	}

	written = snprintf(out, capacity, "hq/v1/%s/%s/%s",
			   s_integration.site_id, child_id, channel);
	return written > 0 && (size_t)written < capacity;
}

static bool build_child_meta_payload(const nodered_child_t *child,
				     char **out_payload)
{
	return build_meta_document(child->device_type, child->contract_rev,
				   child->fw_version, child->name,
				   s_integration.integration_id,
				   child->meta_entities_json, child->unsupported,
				   child->revision_mismatch,
				   out_payload);
}

static bool publish_child_availability_message(const nodered_child_t *child,
					       const char *message)
{
	char topic[NODERED_TOPIC_MAX_LEN];

	if (!integration_is_connected() ||
	    !build_child_topic(child->id, "availability", topic,
			       sizeof(topic))) {
		return false;
	}
	if (!mqtt_app_publish(topic, message, NODERED_PUBLISH_QOS, true)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		return false;
	}
	return true;
}

/** Publish an empty retained document; a non-NULL @p ticket tracks it. */
static bool clear_child_retained_topic(const char *child_id,
				       const char *channel,
				       mqtt_publish_ticket_t *ticket)
{
	char topic[NODERED_TOPIC_MAX_LEN];

	if (!build_child_topic(child_id, channel, topic, sizeof(topic))) {
		return false;
	}
	if (ticket != NULL ?
		    !mqtt_app_publish_tracked(topic, "", true, ticket) :
		    !mqtt_app_publish(topic, "", NODERED_PUBLISH_QOS, true)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		return false;
	}
	return true;
}

/** Take ownership of a refused event document of @p child, to be published by
 *  the pump; false when the child cannot keep it (removed, or its pending
 *  events are full) - the document stays with the caller. The caller holds the
 *  pump lock. */
static bool queue_child_event(nodered_child_t *child, char *document,
			      uint32_t seq)
{
	size_t slot;

	if (child->removing ||
	    child->pending_event_count >= NODERED_CHILD_PENDING_EVENTS_MAX) {
		return false;
	}

	slot = (child->pending_event_head + child->pending_event_count) %
	       NODERED_CHILD_PENDING_EVENTS_MAX;
	child->pending_events[slot].document = document;
	child->pending_events[slot].seq = seq;
	child->pending_event_count++;
	child->pending |= NODERED_CHILD_PENDING_EVENT;
	return true;
}

/**
 * Publish the pending events of one child, oldest first.
 *
 * A document advances only once the transport accepted it: a refusal stops the
 * walk (the order of the events is the order they were numbered in), and the
 * empty document it leaves last is never removed from the child except under
 * the pump lock. The caller holds the pump lock.
 *
 * @return true when no event of @p child is pending anymore.
 */
static bool flush_child_events(nodered_child_t *child)
{
	char topic[NODERED_TOPIC_MAX_LEN];

	while (child->pending_event_count > 0u) {
		nodered_child_event_t *event =
			&child->pending_events[child->pending_event_head];

		if (!integration_is_connected() ||
		    !build_child_topic(child->id, "event", topic,
				       sizeof(topic))) {
			return false;
		}
		if (!mqtt_app_publish(topic, event->document, NODERED_EVENT_QOS,
				      false)) {
			set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
			return false;
		}

		child->event_seq = event->seq;
		cJSON_free(event->document);
		event->document = NULL;
		event->seq = 0u;
		child->pending_event_head =
			(child->pending_event_head + 1u) %
			NODERED_CHILD_PENDING_EVENTS_MAX;
		child->pending_event_count--;
		set_last_error(0);
	}

	child->pending &= (uint8_t)~NODERED_CHILD_PENDING_EVENT;
	return true;
}

/** Give up the clears of @p child that are still tracked: their room in the
 *  transport's table is not left to an eviction. */
static void release_child_clears(nodered_child_t *child)
{
	for (size_t index = 0; index < NODERED_CHILD_CLEARS; index++) {
		if (child->clear_tickets[index] != 0u) {
			mqtt_app_publish_release(child->clear_tickets[index]);
			child->clear_tickets[index] = 0u;
		}
	}
}

/** Drop the whole record of @p child: its pending documents and tracked clears
 *  are released and the slot is empty again. The caller holds the pump lock. */
static void clear_child_slot(nodered_child_t *child)
{
	release_child_clears(child);
	discard_child_pending_events(child);
	memset(child, 0, sizeof(*child));
}

/** Queue the announcement documents of one child for the pending pump.
 *  The caller holds the pump lock across the update. */
static void queue_child_announcement(nodered_child_t *child)
{
	if (!child->removing) {
		child->pending |= NODERED_CHILD_PENDING_META |
				  NODERED_CHILD_PENDING_AVAILABILITY;
		if (child->last_state[0] != '\0') {
			child->pending |= NODERED_CHILD_PENDING_STATE;
		} else if (child->stale_state) {
			child->pending |= NODERED_CHILD_PENDING_CLEAR_STATE;
		}
	}
}

/** Queue the announcement documents of every active child (on connect). */
static void queue_children_announcements(void)
{
	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		nodered_child_t *child = &s_integration.children[index];

		if (child->used && !child->removing) {
			queue_child_announcement(child);
		}
	}
}

/** Is any announcement or removal cleanup still pending? The caller holds
 *  the pump lock. */
static bool has_pending_work(void)
{
	bool pending = s_integration.pending_gateway_meta ||
		       s_integration.pending_gateway_availability ||
		       s_integration.pending_gateway_state;

	for (size_t index = 0;
	     index < HQ_INTEGRATION_CHILDREN_MAX && !pending; index++) {
		const nodered_child_t *child = &s_integration.children[index];

		if (child->used && (child->removing || child->pending != 0u ||
				    child->pending_event_count != 0u)) {
			pending = true;
		}
	}

	return pending;
}

/** The ordered cleanup of a removed child. */
#define NODERED_CHILD_REMOVAL                      \
	(NODERED_CHILD_PENDING_REMOVE_OFFLINE |    \
	 NODERED_CHILD_PENDING_CLEAR_META |        \
	 NODERED_CHILD_PENDING_CLEAR_AVAILABILITY | \
	 NODERED_CHILD_PENDING_CLEAR_STATE)

/** Collect the PUBACKs of the clears of a tombstone. A lost clear starts the
 *  whole cleanup over. The caller holds the pump lock. */
static void confirm_child_removal(nodered_child_t *child)
{
	bool lost = false;

	for (size_t index = 0; index < NODERED_CHILD_CLEARS; index++) {
		mqtt_publish_state_t state;

		if (child->clear_tickets[index] == 0u) {
			continue;
		}
		state = mqtt_app_publish_state(child->clear_tickets[index]);
		if (state != MQTT_PUBLISH_PENDING) {
			child->clear_tickets[index] = 0u;
			lost = lost || state == MQTT_PUBLISH_LOST;
		}
	}
	if (lost) {
		/* The restart sends every clear again, under new tickets. */
		release_child_clears(child);
		child->pending = NODERED_CHILD_REMOVAL;
	}
}

/**
 * Publish the removal cleanup of one child tombstone, in order: `offline`
 * first, then the clears of the retained topics, and release the slot once
 * the broker acknowledged the clears.
 *
 * The offline publication is the prerequisite of every clear: a clear that
 * was accepted before the offline publication would leave a consumer that
 * reconnects in between with a cleared topic and no `offline` that explains
 * it. The sequence therefore stops at the first refusal - all remaining flags
 * stay pending - and a retry resumes at it, so the final publication of the
 * availability topic is always the empty clear.
 *
 * @return true when the whole cleanup was accepted by the transport.
 */
static bool flush_child_removal(nodered_child_t *child)
{
	static const struct {
		uint8_t flag;
		const char *channel;
	} clears[NODERED_CHILD_CLEARS] = {
		{ NODERED_CHILD_PENDING_CLEAR_META, "meta" },
		{ NODERED_CHILD_PENDING_CLEAR_AVAILABILITY, "availability" },
		{ NODERED_CHILD_PENDING_CLEAR_STATE, "state" },
	};

	/* The pump lock is held for the whole walk: the checklist advances only
	 * on an accepted publication, so a refused step stops here and every
	 * retry resumes at it. */
	confirm_child_removal(child);

	if ((child->pending & NODERED_CHILD_PENDING_REMOVE_OFFLINE) != 0u) {
		if (!publish_child_availability_message(
			    child, NODERED_AVAILABILITY_OFFLINE)) {
			return false;
		}
		child->pending &=
			(uint8_t)~NODERED_CHILD_PENDING_REMOVE_OFFLINE;
	}

	for (size_t index = 0; index < NODERED_CHILD_CLEARS; index++) {
		if ((child->pending & clears[index].flag) == 0u) {
			continue;
		}
		if (!clear_child_retained_topic(child->id,
						clears[index].channel,
						&child->clear_tickets[index])) {
			return false;
		}
		child->pending &= (uint8_t)~clears[index].flag;
	}

	confirm_child_removal(child);
	if (child->pending != 0u) {
		return false;
	}
	for (size_t index = 0; index < NODERED_CHILD_CLEARS; index++) {
		if (child->clear_tickets[index] != 0u) {
			return true;
		}
	}

	/* The broker has every clear: the tombstone has nothing left to wait
	 * for. The slot is cleared under the pump lock (held by the caller), so
	 * a reader of the table never sees a half-cleared slot. The pending
	 * event documents of the removed child are released with the record: an
	 * event of a child that no longer exists is not published anymore. */
	clear_child_slot(child);
	return true;
}

/** Publish the pending announcement documents of one active child.
 *  The caller holds the pump lock. */
static bool flush_child_announcement(nodered_child_t *child,
				     bool *out_failed)
{
	char topic[NODERED_TOPIC_MAX_LEN];
	char *meta = NULL;
	uint8_t pending;

	*out_failed = false;
	pending = child->pending;

	if ((pending & NODERED_CHILD_PENDING_META) != 0u) {
		if (!build_child_meta_payload(child, &meta)) {
			set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
			*out_failed = true;
			return false;
		}
		if (!build_child_topic(child->id, "meta", topic,
				       sizeof(topic)) ||
		    !publish_retained(topic, meta)) {
			cJSON_free(meta);
			*out_failed = true;
			return false;
		}
		cJSON_free(meta);
		child->pending &= (uint8_t)~NODERED_CHILD_PENDING_META;
	}

	if ((pending & NODERED_CHILD_PENDING_AVAILABILITY) != 0u) {
		if (!publish_child_availability_message(
			    child, child->online ?
					  NODERED_AVAILABILITY_ONLINE :
					  NODERED_AVAILABILITY_OFFLINE)) {
			*out_failed = true;
			return false;
		}
		child->pending &=
			(uint8_t)~NODERED_CHILD_PENDING_AVAILABILITY;
	}

	/* Only a child added over an unacknowledged removal has this. */
	if ((pending & NODERED_CHILD_PENDING_CLEAR_STATE) != 0u) {
		if (child->last_state[0] == '\0' &&
		    !clear_child_retained_topic(child->id, "state", NULL)) {
			*out_failed = true;
			return false;
		}
		child->pending &=
			(uint8_t)~NODERED_CHILD_PENDING_CLEAR_STATE;
	}

	if ((pending & NODERED_CHILD_PENDING_STATE) != 0u &&
	    child->last_state[0] != '\0') {
		if (!build_child_topic(child->id, "state", topic,
				       sizeof(topic)) ||
		    !publish_retained(topic, child->last_state)) {
			*out_failed = true;
			return false;
		}
		child->pending &= (uint8_t)~NODERED_CHILD_PENDING_STATE;
	} else if ((pending & NODERED_CHILD_PENDING_STATE) != 0u) {
		child->pending &= (uint8_t)~NODERED_CHILD_PENDING_STATE;
	}

	return true;
}

/**
 * Hand every pending announcement and removal cleanup to the transport until
 * its bounded command queue is full or the work is done.
 *
 * A reconnect announces the gateway and every child in one callback that runs
 * on the transport poll thread; the queue that carries the publications cannot
 * drain until the callback returns. Documents that did not fit stay flagged;
 * the retry worker (run_pending_retry()) and the next API
 * call flush them again.
 *
 * The pump lock is held for the whole walk, and every caller that mutates the
 * announcement state of the gateway or a child holds it across its mutation
 * and this flush, so a publication is never built beside an update of the
 * state it was built from.
 *
 * @return true when nothing is left pending.
 */
static bool flush_pending_announcements_locked(void)
{
	bool connected;
	bool meta_pending;
	bool availability_pending;
	bool state_pending;
	bool failed = false;

	if (!s_integration.initialized) {
		return !has_pending_work();
	}

	/* The retry of the timeouts on a platform without the retry timer. */
	expire_pending_commands_locked(0u);

	state_lock();
	connected = s_integration.connected;
	meta_pending = s_integration.pending_gateway_meta;
	availability_pending = s_integration.pending_gateway_availability;
	state_pending = s_integration.pending_gateway_state;
	state_unlock();

	if (!connected || !mqtt_app_is_connected()) {
		goto done;
	}

	/* Removals first: offline and every clear are attempted even when one
	 * of them cannot be queued, so the tombstone never loses checklist
	 * information. */
	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		nodered_child_t *child = &s_integration.children[index];

		if (child->used && child->removing) {
			if (!flush_child_removal(child)) {
				failed = true;
			}
		}
	}

	if (meta_pending) {
		char *meta = NULL;

		if (!build_meta_payload(&meta)) {
			set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
			failed = true;
			goto done;
		}
		if (!publish_retained(s_integration.meta_topic, meta)) {
			cJSON_free(meta);
			failed = true;
			goto done;
		}
		cJSON_free(meta);
		state_lock();
		s_integration.pending_gateway_meta = false;
		s_integration.meta_published = true;
		state_unlock();
	}

	if (availability_pending) {
		if (!publish_availability(NODERED_AVAILABILITY_ONLINE)) {
			failed = true;
			goto done;
		}
		state_lock();
		s_integration.pending_gateway_availability = false;
		state_unlock();
	}

	if (state_pending) {
		if (s_integration.last_state[0] != '\0' &&
		    !publish_retained(s_integration.state_topic,
				      s_integration.last_state)) {
			failed = true;
			goto done;
		}
		state_lock();
		s_integration.pending_gateway_state = false;
		state_unlock();
	}

	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		nodered_child_t *child = &s_integration.children[index];
		bool child_failed = false;

		if (child->used && !child->removing &&
		    !flush_child_announcement(child, &child_failed)) {
			failed = true;
			if (child_failed) {
				goto done;
			}
		}
	}

	/* The refused events of a child come last: an event is about a device a
	 * consumer has already been told about by the announcement above. */
	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		nodered_child_t *child = &s_integration.children[index];

		if (child->used && !child->removing &&
		    child->pending_event_count > 0u &&
		    !flush_child_events(child)) {
			failed = true;
			goto done;
		}
	}

done:
	return (failed ? false : true) && !has_pending_work();
}

/** Flush the pending announcements (see flush_pending_announcements_locked())
 *  without holding the pump lock across a mutation. */
static bool flush_pending_announcements(void)
{
	bool done;

	pump_lock();
	done = flush_pending_announcements_locked();
	pump_unlock();
	return done;
}

/* ------------------------------------------------------------------------- */
/* Deferred retry of the pending announcements                                */
/* ------------------------------------------------------------------------- */

/**
 * The work of one retry period: hand the pending announcements to the
 * transport and time the deferred commands out. A period with nothing pending
 * costs the pending scan alone, and a disconnected session is left alone: the
 * next connect republishes everything, and no deferred command expires before
 * it.
 */
static void run_pending_retry(void)
{
	bool connected;

	/* The pending scan, the child table and the flush are one pump
	 * operation: a child slot is never read beside a removal or an API
	 * update holding the pump lock. */
	pump_lock();
	expire_pending_commands_locked(0u);
	state_lock();
	connected = s_integration.initialized && s_integration.connected;
	state_unlock();
	if (connected && has_pending_work()) {
		/* The API functions flush synchronously before their own
		 * publication too; this is the retry that needs no further call:
		 * an idle application (and the health publication switched off)
		 * still gets every pending document handed over. */
		(void)flush_pending_announcements_locked();
	}
	pump_unlock();
}

/**
 * The worker of the retry timer. The work waits for the pump lock, which is
 * held while a command handler runs on the transport task, so it cannot run on
 * the timer daemon: every software timer of the system would wait with it.
 */
static void pending_retry_task(void *arg)
{
	(void)arg;

	for (;;) {
		(void)osal_bin_sem_take(s_pending_retry_signal);
		if (atomic_load(&s_pending_retry_stop)) {
			break;
		}
		run_pending_retry();
	}

	(void)osal_bin_sem_give(s_pending_retry_exited);
#ifdef ESP_PLATFORM
	/* A FreeRTOS task must not return: wait to be deleted. */
	for (;;) {
		(void)osal_task_delay_ms(1000u);
	}
#endif
}

/**
 * OSAL timer callback: only wake the worker, never wait.
 *
 * The callback never touches its own timer: a start or stop of a timer from
 * its own callback only queues a command for the timer service, which a
 * concurrent osal_timer_delete() (hq_integration_deinit()) could order behind
 * its delete command - after the handle was already destroyed. The timer is
 * therefore periodic and runs for the whole session.
 */
static void pending_retry_timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;
	(void)osal_bin_sem_give(s_pending_retry_signal);
}

static bool start_pending_retry_worker(void)
{
	size_t stack_size = CONFIG_HQ_NODERED_WORKER_STACK_SIZE;

	if (s_pending_retry_worker_running) {
		return true;
	}
#ifndef ESP_PLATFORM
	/* A host thread needs more than the target's task. */
	if (stack_size < 4u * OSAL_TASK_MIN_STACK_SIZE) {
		stack_size = 4u * OSAL_TASK_MIN_STACK_SIZE;
	}
#endif
	if (osal_bin_sem_create(&s_pending_retry_signal, "nodered_retry",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS) {
		return false;
	}
	if (osal_bin_sem_create(&s_pending_retry_exited, "nodered_exit",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS) {
		(void)osal_bin_sem_delete(s_pending_retry_signal);
		return false;
	}
	atomic_store(&s_pending_retry_stop, false);
	if (osal_task_create(&s_pending_retry_task, "nodered_retry",
			     pending_retry_task, NULL, NULL, stack_size,
			     NODERED_WORKER_PRIORITY, NULL) != OSAL_SUCCESS) {
		(void)osal_bin_sem_delete(s_pending_retry_exited);
		(void)osal_bin_sem_delete(s_pending_retry_signal);
		return false;
	}
	s_pending_retry_worker_running = true;
	return true;
}

/** Join the worker. The timer that wakes it must be deleted already. */
static void stop_pending_retry_worker(void)
{
	if (!s_pending_retry_worker_running) {
		return;
	}
	atomic_store(&s_pending_retry_stop, true);
	(void)osal_bin_sem_give(s_pending_retry_signal);
	(void)osal_bin_sem_take(s_pending_retry_exited);
	(void)osal_task_delete(s_pending_retry_task);
	(void)osal_bin_sem_delete(s_pending_retry_exited);
	(void)osal_bin_sem_delete(s_pending_retry_signal);
	s_pending_retry_worker_running = false;
}

/**
 * Delete the allocated pending-retry timer.
 *
 * Same contract as delete_health_timer(): only OSAL_SUCCESS forgets the
 * timer, a context the OSAL refuses (osal_timer_delete_can_complete() is
 * false) keeps the handle for a later deinit, and every other failure is
 * retried until it succeeds.
 *
 * @return true when the timer is gone (or was never allocated).
 */
static bool delete_pending_retry_timer(void)
{
	if (!s_pending_retry_timer_allocated) {
		return true;
	}

	if (!osal_timer_delete_can_complete(s_pending_retry_timer)) {
		osal_log_error(
			"[nodered] pending retry timer cannot be deleted from "
			"this context; keeping it");
		return false;
	}

	for (;;) {
		osal_status_t status =
			osal_timer_delete(s_pending_retry_timer,
					  OSAL_MAX_DELAY);

		if (status == OSAL_SUCCESS) {
			s_pending_retry_timer = NULL;
			s_pending_retry_timer_allocated = false;
			return true;
		}

		osal_log_warning(
			"[nodered] pending retry timer not deleted (status=%d)",
			(int)status);
		(void)osal_task_delay_ms(1u);
	}
}

/**
 * Allocate and start the periodic timer of the deferred retry
 * (hq_integration_init()).
 *
 * A platform that cannot give the session the timer (the bounded ESP timer
 * table is full) keeps the API-call flush as the only retry: the session
 * runs, and a pending document just waits for the next API call instead of
 * the timer.
 */
static void start_pending_retry_timer(void)
{
	if (s_pending_retry_timer_allocated) {
		return;
	}
	if (!start_pending_retry_worker()) {
		osal_log_warning("[nodered] pending retry task not created");
		return;
	}
	if (osal_timer_create(&s_pending_retry_timer, "nodered_pending",
			     NODERED_PENDING_RETRY_PERIOD_MS, true,
			     pending_retry_timer_callback, NULL, NULL,
			     0u) != OSAL_SUCCESS) {
		s_pending_retry_timer = NULL;
		osal_log_warning("[nodered] pending retry timer not created");
		stop_pending_retry_worker();
		return;
	}
	s_pending_retry_timer_allocated = true;

	if (osal_timer_start(s_pending_retry_timer, OSAL_MAX_DELAY) !=
	    OSAL_SUCCESS) {
		osal_log_warning("[nodered] pending retry timer not started");
		/* A failed delete keeps the handle and the allocated flag, so the
		 * hq_integration_deinit() of this session finishes it instead of
		 * leaking the bounded timer slot. */
		if (delete_pending_retry_timer()) {
			stop_pending_retry_worker();
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Events                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * Build the `event_id` of the event with sequence number @p seq:
 * `<boot id>-<seq>`.
 *
 * The boot id is the half that tells two boots of the same device apart, the
 * sequence number the half that orders the events of one boot, so a consumer
 * that de-duplicates on `event_id` neither drops the first event of a restart
 * nor delivers a redelivery twice.
 */
static bool build_event_id(uint32_t seq, char *out, size_t capacity)
{
	int written = snprintf(out, capacity, "%08" PRIx32 "-%" PRIu32,
			       s_integration.boot_id, seq);

	return written > 0 && (size_t)written < capacity;
}
/**
 * Replace the sequence number of the last event published: the next event of
 * the session is numbered from here.
 *
 * Only tests use it: reaching the end of the 32-bit counter takes four billion
 * events, so the refusal of a publication at UINT32_MAX is verified from a
 * counter set next to it.
 */
void nodered_integration_set_event_seq(uint32_t seq)
{
	event_lock();
	s_integration.event_seq = seq;
	event_unlock();
}

/** Parse the optional `data` object of an event.
 *
 *  A malformed document is an invalid argument of the call, whatever the state
 *  of the transport. @p *out_data is NULL when the event carries no data.
 */
static hq_integration_result_t parse_event_data(const char *data_json,
						cJSON **out_data)
{
	cJSON *data;

	*out_data = NULL;
	if (is_blank(data_json)) {
		return HQ_INTEGRATION_OK;
	}
	data = cJSON_ParseWithOpts(data_json, NULL, true);
	if (data == NULL || !cJSON_IsObject(data)) {
		cJSON_Delete(data);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	*out_data = data;
	return HQ_INTEGRATION_OK;
}

/**
 * Build the document of one event from @p *seq_field, without publishing it
 * and without taking the sequence number.
 *
 * The document is built whole or not at all: a member that cannot be
 * allocated fails the publication instead of putting a document the schema
 * refuses on the wire. @p data is consumed (it becomes the `data` member of
 * the document, or is released).
 *
 * @param[out] out_seq     Sequence number the document was numbered with.
 * @param[out] out_printed The printed document (cJSON_free()), NULL on error.
 */
static hq_integration_result_t build_event_document(const char *entity,
						    const char *name,
						    cJSON *data,
						    const uint32_t *seq_field,
						    uint32_t *out_seq,
						    char **out_printed)
{
	cJSON *root = NULL;
	char event_id[NODERED_EVENT_ID_MAX_LEN];
	char *printed = NULL;
	uint32_t seq;
	hq_integration_result_t result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;

	*out_seq = 0u;
	*out_printed = NULL;

	/* The sequence number of the next event: it advances only once the event
	 * is on the wire, so a publication that failed is retried with the same
	 * `seq` and `event_id` instead of a gap. It never wraps back to 1: a
	 * consumer that de-duplicates on `event_id` would take the event of a
	 * wrapped counter for the first event of this boot. */
	if (*seq_field == UINT32_MAX) {
		osal_log_error("[nodered] event sequence number exhausted");
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	seq = *seq_field + 1u;
	if (!build_event_id(seq, event_id, sizeof(event_id))) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}

	root = cJSON_CreateObject();
	if (root == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	/* Every member but `data` is required by the event_payload schema: a
	 * document that lost one to an allocation failure would be published as a
	 * schema-invalid event, and its `seq` would be spent, so the publication
	 * is refused here and the sequence number is left untouched. */
	if (cJSON_AddNumberToObject(root, "v", 1) == NULL ||
	    cJSON_AddNumberToObject(root, "ts", (double)device_clock_ms()) ==
		    NULL ||
	    cJSON_AddNumberToObject(root, "seq", (double)seq) == NULL ||
	    cJSON_AddStringToObject(root, "event_id", event_id) == NULL ||
	    cJSON_AddStringToObject(root, "entity", entity) == NULL ||
	    cJSON_AddStringToObject(root, "name", name) == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	if (data != NULL) {
		if (cJSON_AddItemToObject(root, "data", data) == 0) {
			result = HQ_INTEGRATION_ERR_NO_RESOURCE;
			goto done;
		}
		data = NULL; /* the document owns it now. */
	}

	printed = cJSON_PrintUnformatted(root);
	if (printed == NULL) {
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	/* One MQTT message carries the event: a document the transport would
	 * always refuse is reported as an invalid argument of the publication,
	 * not as a transport failure that a retry could fix. */
	if (strlen(printed) >= NODERED_MESSAGE_MAX_BYTES) {
		result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		goto done;
	}

	*out_seq = seq;
	*out_printed = printed;
	printed = NULL;
	result = HQ_INTEGRATION_OK;

done:
	cJSON_Delete(data);
	cJSON_Delete(root);
	if (printed != NULL) {
		cJSON_free(printed);
	}
	return result;
}

/**
 * Publish one event_payload on @p topic, numbering it from @p *seq_field.
 *
 * A refused event does not spend its sequence number (see
 * build_event_document()).
 */
static hq_integration_result_t publish_event_document(const char *topic,
						      uint32_t *seq_field,
						      const char *entity,
						      const char *name,
						      const char *data_json)
{
	cJSON *data = NULL;
	char *printed = NULL;
	uint32_t seq = 0u;
	bool connected;
	hq_integration_result_t result;

	result = parse_event_data(data_json, &data);
	if (result != HQ_INTEGRATION_OK) {
		return result;
	}

	/* A snapshot of the connection, not a read beside it: the transport
	 * reports it from its own thread. */
	state_lock();
	connected = s_integration.connected;
	state_unlock();
	if (!connected || !mqtt_app_is_connected()) {
		cJSON_Delete(data);
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	result = build_event_document(entity, name, data, seq_field, &seq,
				      &printed);
	if (result != HQ_INTEGRATION_OK) {
		return result;
	}
	if (!mqtt_app_publish(topic, printed, NODERED_EVENT_QOS, false)) {
		cJSON_free(printed);
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	cJSON_free(printed);
	*seq_field = seq;
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

/* ------------------------------------------------------------------------- */
/* Health                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * The session state a health document reports, copied under the state lock in
 * one piece: the uptime sample and the wall-clock fields come from the same
 * lock hold, so a heartbeat recorded after the sample but before the copy is
 * either entirely present or entirely absent.
 */
typedef struct nodered_health_snapshot {
	bool initialized;
	bool connected;
	/** Uptime and wall-clock state at the same point in time. */
	nodered_clock_snapshot_t clock;
	/** Broker sessions re-established since init(). */
	uint32_t reconnects;
} nodered_health_snapshot_t;

/**
 * Copy the health state under the state lock.
 *
 * The uptime is sampled under the same lock as the clock fields: a heartbeat
 * committed from the transport thread between the sample and the copy would
 * otherwise pair a stale uptime with a newer heartbeat and invent elapsed
 * time.
 */
static void take_health_snapshot(nodered_health_snapshot_t *out)
{
	state_lock();
	out->initialized = s_integration.initialized;
	out->connected = s_integration.connected;
	out->clock.now_ms = uptime_ms();
	out->clock.valid = s_integration.clock_valid;
	out->clock.ts_ms = s_integration.clock_ts_ms;
	out->clock.heartbeat_uptime_ms = s_integration.clock_uptime_ms;
	out->reconnects = s_integration.connects > 0u ?
				  s_integration.connects - 1u :
				  0u;
	state_unlock();
}

/**
 * Build the `health` document of the session @p snapshot describes.
 *
 * `ts` is the device clock at the sample, `uptime_ms` the monotonic uptime of
 * the same sample, `reconnects` the number of times the broker session was
 * re-established since init() and `free_heap_bytes` the free heap of the
 * platform, which is left out when the platform reports none
 * (osal_task_get_free_heap_bytes(): the host build has no heap of its own).
 *
 * @param[in]  snapshot    Health state sampled under the state lock.
 * @param[out] out_payload Heap string of the document; the caller releases it
 *                         with cJSON_free().
 *
 * @return true when the document was built.
 */
static bool build_health_payload(const nodered_health_snapshot_t *snapshot,
				 char **out_payload)
{
	cJSON *root;
	char *printed;
	uint32_t free_bytes = 0;

	root = cJSON_CreateObject();
	if (root == NULL) {
		return false;
	}

	if (cJSON_AddNumberToObject(root, "v", 1) == NULL ||
	    cJSON_AddNumberToObject(root, "ts",
				    (double)snapshot_clock_ms(
					    &snapshot->clock)) == NULL ||
	    cJSON_AddNumberToObject(root, "uptime_ms",
				    (double)snapshot->clock.now_ms) == NULL ||
	    cJSON_AddNumberToObject(root, "reconnects",
				    (double)snapshot->reconnects) == NULL) {
		cJSON_Delete(root);
		return false;
	}
	if (s_free_heap_source != NULL &&
	    s_free_heap_source(&free_bytes) &&
	    cJSON_AddNumberToObject(root, "free_heap_bytes",
				    (double)free_bytes) == NULL) {
		cJSON_Delete(root);
		return false;
	}

	printed = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (printed == NULL) {
		return false;
	}

	*out_payload = printed;
	return true;
}

/**
 * Publish the `health` document of the device (QoS 0, not retained).
 *
 * The component exports no header of its own, so the function is declared
 * where it is used: the health timer of this component, and the unit tests,
 * which must not wait CONFIG_HQ_NODERED_HEALTH_PERIOD_S seconds for it.
 */
hq_integration_result_t nodered_integration_publish_health(void)
{
	nodered_health_snapshot_t snapshot;
	char *payload = NULL;

	take_health_snapshot(&snapshot);
	if (!snapshot.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (!snapshot.connected || !mqtt_app_is_connected()) {
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	if (!build_health_payload(&snapshot, &payload)) {
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}

	if (!mqtt_app_publish(s_integration.health_topic, payload,
			      NODERED_HEALTH_QOS, false)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		cJSON_free(payload);
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	cJSON_free(payload);
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

/** OSAL timer callback: one `health` document per configured period. */
static void health_timer_callback(osal_timer_id_t timer_id)
{
	(void)timer_id;

	(void)nodered_integration_publish_health();
}

/**
 * Delete the allocated health timer.
 *
 * Only OSAL_SUCCESS forgets the timer: every failure keeps the handle and the
 * allocated flag, so a retry names the same timer. The OSAL_MAX_DELAY
 * timeout lets the OSAL wait for room in the timer command queue, so a
 * transient queue failure is waited out by the backend; a context the OSAL
 * refuses (osal_timer_delete_can_complete() is false) cannot succeed by
 * retrying and is left for a later call from a task context.
 *
 * @param[in] retry  Keep retrying a failed delete until it succeeds or the
 *                   caller context is refused. When false, one attempt is
 *                   made and a failed delete leaves the timer for a later
 *                   deinit.
 *
 * @return true when the timer is gone (or was never allocated).
 */
static bool delete_health_timer(bool retry)
{
	if (!s_health_timer_allocated) {
		return true;
	}

	if (!osal_timer_delete_can_complete(s_health_timer)) {
		osal_log_error(
			"[nodered] health timer cannot be deleted from this "
			"context; keeping it");
		return false;
	}

	for (;;) {
		osal_status_t status = s_health_timer_delete_source(
			s_health_timer, OSAL_MAX_DELAY);

		if (status == OSAL_SUCCESS) {
			s_health_timer = NULL;
			s_health_timer_allocated = false;
			s_health_timer_started = false;
			return true;
		}

		osal_log_warning(
			"[nodered] health timer not deleted (status=%d)",
			(int)status);
		if (!retry) {
			return false;
		}
		(void)osal_task_delay_ms(1u);
	}
}

/**
 * Start the periodic health publication when the configured period is not 0.
 *
 * The publication is diagnostics, not part of a session: a platform that
 * cannot give the bridge a timer (the timer table is full) logs it and keeps
 * the session from init() running instead of failing the integration. The
 * timer is allocated before it is started, so a failed start still owns the
 * timer slot and the cleanup or a later deinit releases it.
 */
static void start_health_timer(void)
{
	if (s_health_period_s == 0u) {
		return;
	}

	if (s_health_timer_allocated) {
		return;
	}

	if (osal_timer_create(&s_health_timer, "nodered_health",
			      s_health_period_s * 1000u, true,
			      health_timer_callback, NULL, NULL,
			      0u) != OSAL_SUCCESS) {
		s_health_timer = NULL;
		osal_log_warning("[nodered] health timer not created");
		return;
	}
	s_health_timer_allocated = true;
	s_health_timer_started = false;

	if (s_health_timer_start_source(s_health_timer, 0u) != OSAL_SUCCESS) {
		osal_log_warning("[nodered] health timer not started");
		/* A failed delete keeps the handle and the allocated flag, so
		 * the next hq_integration_deinit() finishes it instead of
		 * leaking the bounded ESP timer slot. */
		(void)delete_health_timer(false);
		return;
	}

	s_health_timer_started = true;
}

/**
 * Stop and delete the health timer. osal_timer_delete() waits for a running
 * callback on every OSAL, so no publication is still running when this
 * returns true.
 *
 * A delete that keeps failing is retried until it succeeds; a refused context
 * is logged and keeps the timer, and the caller must not tear the session
 * down.
 *
 * @return true when the timer is deleted (or was never allocated), false
 *         when the caller context cannot delete it.
 */
static bool stop_health_timer(void)
{
	if (!s_health_timer_allocated) {
		return true;
	}

	if (!osal_timer_delete_can_complete(s_health_timer)) {
		osal_log_error(
			"[nodered] health timer cannot be deleted from this "
			"context; keeping it");
		return false;
	}

	if (s_health_timer_started) {
		(void)osal_timer_stop(s_health_timer, OSAL_MAX_DELAY);
	}

	return delete_health_timer(true);
}

/**
 * Replace the free-heap source of the health document (NULL restores the
 * platform capability, osal_task_get_free_heap_bytes()).
 *
 * Only tests use it: the host build has no heap of its own, so a test that
 * asserts the `free_heap_bytes` member injects a source that reports one.
 */
void nodered_integration_set_free_heap_source(bool (*source)(uint32_t *bytes))
{
	s_free_heap_source = source != NULL ? source : platform_free_heap_bytes;
}

/**
 * Replace the period of the periodic health document in seconds (0 switches
 * the publication off).
 *
 * Only tests use it, and only before hq_integration_init(): the period of
 * Kconfig (HQ_NODERED_HEALTH_PERIOD_S) is armed when the timer is created.
 */
void nodered_integration_set_health_period_s(uint32_t period_s)
{
	s_health_period_s = period_s;
}

/**
 * Replace the source of osal_timer_start() for the health timer (NULL
 * restores the platform call).
 *
 * Only tests use it: the host timer starts reliably, so a test that exercises
 * the start-failure cleanup injects a source that fails.
 */
void nodered_integration_set_health_timer_start_source(
	osal_status_t (*source)(osal_timer_id_t, uint32_t))
{
	s_health_timer_start_source =
		source != NULL ? source : osal_timer_start;
}

/**
 * Replace the source of osal_timer_delete() for the health timer (NULL
 * restores the platform call).
 *
 * Only tests use it: on the host osal_timer_delete() only fails from the
 * timer's own callback, so a test that exercises the retry of a failed
 * delete injects a source that fails until the test clears the fault.
 */
void nodered_integration_set_health_timer_delete_source(
	osal_status_t (*source)(osal_timer_id_t, uint32_t))
{
	s_health_timer_delete_source =
		source != NULL ? source : osal_timer_delete;
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * Match @p topic against the device command filter
 * (`hq/v1/<site>/<id>/cmd/+`) and return the command name.
 *
 * The filter matches one topic level, so the name may not contain a `/` and
 * may not be empty.
 */
static bool match_command_topic(const char *topic, const char **name)
{
	const char *filter = s_integration.command_filter;
	size_t prefix_length;
	const char *rest;

	if (topic == NULL || name == NULL || filter[0] == '\0') {
		return false;
	}

	prefix_length = strlen(filter);
	if (prefix_length < 2u || filter[prefix_length - 1u] != '+') {
		return false;
	}
	/* The part before the wildcard is the literal topic prefix (".../cmd/"). */
	prefix_length -= 1u;
	if (strncmp(topic, filter, prefix_length) != 0) {
		return false;
	}

	rest = topic + prefix_length;
	if (rest[0] == '\0' || strchr(rest, '/') != NULL) {
		return false;
	}

	*name = rest;
	return true;
}

/**
 * Match @p topic against a child command subscription
 * (`hq/v1/<site>/<child id>/cmd/+`) and return the child id and the command
 * name.
 */
static bool match_child_command_topic(const char *topic, char *child_id,
				      size_t child_id_size,
				      const char **name)
{
	char prefix[sizeof("hq/v1/") + HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	const char *rest;
	const char *slash;
	size_t id_length;
	size_t prefix_length;
	int written;

	if (topic == NULL || child_id == NULL || child_id_size == 0u ||
	    name == NULL) {
		return false;
	}

	written = snprintf(prefix, sizeof(prefix), "hq/v1/%s/",
			   s_integration.site_id);
	if (written <= 0 || (size_t)written >= sizeof(prefix)) {
		return false;
	}
	prefix_length = (size_t)written;
	if (strncmp(topic, prefix, prefix_length) != 0) {
		return false;
	}

	rest = topic + prefix_length;
	slash = strchr(rest, '/');
	if (slash == NULL || slash == rest) {
		return false;
	}
	id_length = (size_t)(slash - rest);
	if (id_length >= child_id_size ||
	    strncmp(slash, "/cmd/", strlen("/cmd/")) != 0) {
		return false;
	}
	rest = slash + strlen("/cmd/");
	if (rest[0] == '\0' || strchr(rest, '/') != NULL) {
		return false;
	}

	memcpy(child_id, topic + prefix_length, id_length);
	child_id[id_length] = '\0';
	*name = rest;
	return true;
}

static bool copy_command_payload(const char *message, size_t message_len,
				 char *buffer, size_t buffer_size)
{
	if (buffer_size == 0u) {
		return false;
	}
	if (message == NULL) {
		buffer[0] = '\0';
		return true;
	}
	if (message_len >= buffer_size) {
		return false;
	}
	memcpy(buffer, message, message_len);
	buffer[message_len] = '\0';
	return true;
}

static bool extract_corr_id(const cJSON *root, char *out, size_t out_size)
{
	const cJSON *member;
	size_t length;

	if (out_size == 0u) {
		return false;
	}
	out[0] = '\0';
	member = cJSON_GetObjectItemCaseSensitive(root, "corr_id");
	if (!cJSON_IsString(member) || member->valuestring == NULL) {
		return true;
	}
	length = strlen(member->valuestring);
	if (length >= out_size) {
		/* Unreachable for a message the transport delivers (the output is
		 * sized from the complete message), but keep the longest prefix
		 * so a defensive rejection is still correlatable. */
		memcpy(out, member->valuestring, out_size - 1u);
		out[out_size - 1u] = '\0';
		return false;
	}
	memcpy(out, member->valuestring, length);
	out[length] = '\0';
	return true;
}

static bool number_is_integer(const cJSON *member)
{
	double value;
	long long whole;

	if (member == NULL || !cJSON_IsNumber(member)) {
		return false;
	}
	value = member->valuedouble;
	if (!(value >= -9007199254740992.0 && value <= 9007199254740992.0)) {
		return false;
	}
	whole = (long long)value;
	return (double)whole == value;
}

static bool command_member_is_known(const char *name)
{
	return strcmp(name, "v") == 0 || strcmp(name, "ts") == 0 ||
	       strcmp(name, "command_id") == 0 ||
	       strcmp(name, "corr_id") == 0 ||
	       strcmp(name, "expires_at") == 0 ||
	       strcmp(name, "params") == 0;
}

/**
 * Validate the command_payload envelope of contracts/mqtt.asyncapi.yaml.
 *
 * The command_id and corr_id members are the identity of a command and its
 * result; `v` is the schema version. An unknown version or a missing identity
 * must be answered with a negative result instead of reaching the handler.
 *
 * @param[in]  root            Parsed payload document.
 * @param[out] params_out      The optional `params` object, or NULL when
 *                             absent. It stays owned by @p root.
 * @param[out] command_id_out  The idempotency key of the command. It stays
 *                             owned by @p root.
 * @param[out] expires_at_out  The expiry of the command. It stays owned by
 *                             @p root.
 *
 * @return NULL when the document is valid, otherwise a short description of
 *         the envelope error.
 */
static const char *validate_command_envelope(const cJSON *root,
					     const cJSON **params_out,
					     const char **command_id_out,
					     const cJSON **expires_at_out)
{
	const cJSON *v;
	const cJSON *command_id;
	const cJSON *corr_id;
	const cJSON *ts;
	const cJSON *expires_at;
	const cJSON *params;
	const cJSON *member;

	if (!cJSON_IsObject(root)) {
		return "command payload is not a JSON object";
	}

	v = cJSON_GetObjectItemCaseSensitive(root, "v");
	if (!number_is_integer(v) || v->valuedouble != 1.0) {
		return "unsupported command payload version";
	}

	command_id = cJSON_GetObjectItemCaseSensitive(root, "command_id");
	if (!cJSON_IsString(command_id) || command_id->valuestring == NULL ||
	    command_id->valuestring[0] == '\0') {
		return "missing command_id";
	}

	corr_id = cJSON_GetObjectItemCaseSensitive(root, "corr_id");
	if (!cJSON_IsString(corr_id) || corr_id->valuestring == NULL ||
	    corr_id->valuestring[0] == '\0') {
		return "missing corr_id";
	}

	ts = cJSON_GetObjectItemCaseSensitive(root, "ts");
	if (ts == NULL) {
		return "missing ts";
	}
	if (!number_is_integer(ts)) {
		return "malformed ts";
	}

	expires_at = cJSON_GetObjectItemCaseSensitive(root, "expires_at");
	if (expires_at == NULL) {
		return "missing expires_at";
	}
	if (!number_is_integer(expires_at)) {
		return "malformed expires_at";
	}

	params = cJSON_GetObjectItemCaseSensitive(root, "params");
	if (params != NULL && !cJSON_IsObject(params)) {
		return "malformed params";
	}

	for (member = root->child; member != NULL; member = member->next) {
		if (member->string == NULL ||
		    !command_member_is_known(member->string)) {
			return "unknown command payload member";
		}
	}

	if (params_out != NULL) {
		*params_out = params;
	}
	if (command_id_out != NULL) {
		*command_id_out = command_id->valuestring;
	}
	if (expires_at_out != NULL) {
		*expires_at_out = expires_at;
	}
	return NULL;
}

/**
 * Publish a command_result_payload on `.../cmd/<name>/res`.
 *
 * The result carries the envelope members of the contract (`v`, `ts`,
 * `corr_id`, `ok`, `code`, optional `error`) and the handler's answer as the
 * nested `response` member: any JSON value, owned by this function from the
 * call on. A string `code` in an object response takes precedence over the
 * default @p code and a string `error` over @p error.
 */
/* Returns false when the result was not sent but can be sent later. */
static bool publish_command_result(const char *device_id, const char *name,
				   const char *corr_id, bool ok,
				   const char *code, const char *error,
				   cJSON *response)
{
	char topic[NODERED_TOPIC_MAX_LEN];
	cJSON *result;
	const char *effective_code = code;
	const char *effective_error = error;
	char *printed;
	int written;
	bool sent;

	written = snprintf(topic, sizeof(topic), "hq/v1/%s/%s/cmd/%s/res",
			   s_integration.site_id, device_id, name);
	if (written < 0 || (size_t)written >= sizeof(topic)) {
		set_last_error(HQ_INTEGRATION_ERR_INVALID_ARGUMENT);
		cJSON_Delete(response);
		osal_log_warning("[nodered] command result topic too long");
		return true;
	}

	if (cJSON_IsObject(response)) {
		const cJSON *code_member =
			cJSON_GetObjectItemCaseSensitive(response, "code");
		const cJSON *error_member =
			cJSON_GetObjectItemCaseSensitive(response, "error");

		if (cJSON_IsString(code_member) &&
		    code_member->valuestring != NULL &&
		    code_member->valuestring[0] != '\0') {
			effective_code = code_member->valuestring;
		}
		if (cJSON_IsString(error_member) &&
		    error_member->valuestring != NULL &&
		    error_member->valuestring[0] != '\0') {
			effective_error = error_member->valuestring;
		}
	}

	result = cJSON_CreateObject();
	if (result == NULL) {
		cJSON_Delete(response);
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
		return false;
	}

	(void)cJSON_AddNumberToObject(result, "v", 1);
	(void)cJSON_AddNumberToObject(result, "ts",
				      (double)device_clock_ms());
	(void)cJSON_AddStringToObject(result, "corr_id", corr_id);
	(void)cJSON_AddBoolToObject(result, "ok", ok);
	(void)cJSON_AddStringToObject(result, "code",
				      effective_code != NULL ? effective_code :
							       "");
	if (effective_error != NULL) {
		(void)cJSON_AddStringToObject(result, "error",
					      effective_error);
	}
	if (response != NULL) {
		(void)cJSON_AddItemToObject(result, "response", response);
	}

	printed = cJSON_PrintUnformatted(result);
	cJSON_Delete(result);
	if (printed == NULL) {
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
		return false;
	}

	sent = mqtt_app_publish(topic, printed, NODERED_COMMAND_QOS, false);
	if (!sent) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		osal_log_warning(
			"[nodered] command result publication failed (len=%u)",
			(unsigned)strlen(printed));
	}
	cJSON_free(printed);
	return sent;
}

/** Is @p outcome answered with a result the window keeps? */
static bool outcome_keeps_response(nodered_command_outcome_t outcome)
{
	return outcome == NODERED_COMMAND_OUTCOME_OK ||
	       outcome == NODERED_COMMAND_OUTCOME_REJECTED;
}

/** `ok`, `code` and `error` of the result of an outcome (see
 *  publish_command_outcome()). */
static void outcome_result(nodered_command_outcome_t outcome, bool *ok_out,
			   const char **code_out, const char **error_out)
{
	switch (outcome) {
	case NODERED_COMMAND_OUTCOME_OK:
		*ok_out = true;
		*code_out = "ok";
		*error_out = NULL;
		break;
	case NODERED_COMMAND_OUTCOME_REJECTED:
		*ok_out = false;
		*code_out = "rejected";
		*error_out = "rejected";
		break;
	case NODERED_COMMAND_OUTCOME_ERROR:
		*ok_out = false;
		*code_out = "error";
		*error_out = "invalid handler response";
		break;
	case NODERED_COMMAND_OUTCOME_EXPIRED:
		*ok_out = false;
		*code_out = "expired";
		*error_out = "expired";
		break;
	case NODERED_COMMAND_OUTCOME_NO_RESOURCE:
		*ok_out = false;
		*code_out = "error";
		*error_out = "command context unavailable";
		break;
	case NODERED_COMMAND_OUTCOME_TIMEOUT:
		*ok_out = false;
		*code_out = "timeout";
		*error_out = "timeout";
		break;
	case NODERED_COMMAND_OUTCOME_UNKNOWN_COMMAND:
	default:
		*ok_out = false;
		*code_out = "unknown_command";
		*error_out = "unknown command";
		break;
	}
}

/**
 * Publish the result of @p outcome on `.../cmd/<name>/res`, with the answer
 * @p response_text the handler gave (as it wrote it, NULL or "" when it gave
 * none).
 *
 * The live command and a duplicate answered from the window go through this
 * one function, so a duplicate publishes the document the command published:
 * the `corr_id` is the one of the request being answered and `ts` is the
 * current device clock, everything else comes from the outcome and the stored
 * answer.
 *
 * @return The outcome actually published: a handler answer that is not a JSON
 *         document turns an accepted or rejected command into
 *         #NODERED_COMMAND_OUTCOME_ERROR, so the window keeps what was
 *         answered.
 */
static nodered_command_outcome_t
publish_command_outcome(const char *device_id, const char *name,
			const char *corr_id, nodered_command_outcome_t outcome,
			const char *response_text, bool *sent_out)
{
	cJSON *response = NULL;
	bool ok;
	const char *code;
	const char *error;

	if (outcome_keeps_response(outcome) && response_text != NULL &&
	    response_text[0] != '\0') {
		response = cJSON_ParseWithOpts(response_text, NULL, true);
		if (response == NULL) {
			/* A document the handler answered that is not JSON would
			 * report an outcome it never expressed, so the answer
			 * becomes a negative result instead. */
			osal_log_warning(
				"[nodered] handler response is not JSON");
			outcome = NODERED_COMMAND_OUTCOME_ERROR;
		}
	}

	outcome_result(outcome, &ok, &code, &error);
	const bool sent = publish_command_result(device_id, name, corr_id, ok,
						 code, error, response);

	if (sent_out != NULL) {
		*sent_out = sent;
	}
	return outcome;
}

/**
 * Find @p command_id in the window of the most recent commands.
 *
 * @return The record of the command, or NULL when the id is not in the window.
 */
static const nodered_command_record_t *
command_window_find(const char *device_id, const char *command_id)
{
	for (size_t index = 0; index < NODERED_COMMAND_WINDOW; index++) {
		const nodered_command_record_t *record =
			&s_command_window[index];

		if (record->used &&
		    strcmp(record->device_id, device_id) == 0 &&
		    strcmp(record_command_id(record), command_id) == 0) {
			return record;
		}
	}

	return NULL;
}

/**
 * Keep the result of @p command_id in the window, overwriting the oldest
 * command of it.
 *
 * Every command_id the envelope accepts is kept: an id too long for the inline
 * field of the record is copied to the heap, so a redelivery of any valid
 * command is answered from the window. Only a command whose id cannot be
 * allocated at all — the heap is exhausted — is dropped from the window, and
 * that is logged; the command itself is still answered.
 */
static void command_window_store(const char *device_id,
				 const char *command_id,
				 nodered_command_outcome_t outcome,
				 const char *response_text)
{
	nodered_command_record_t *record;
	size_t length = strlen(command_id);
	char *long_id = NULL;

	if (length > NODERED_COMMAND_ID_MAX_LEN) {
		long_id = malloc(length + 1u);
		if (long_id == NULL) {
			osal_log_warning(
				"[nodered] command_id of %u bytes left out of "
				"the idempotency window: no memory",
				(unsigned)length);
			return;
		}
		memcpy(long_id, command_id, length + 1u);
	}

	record = &s_command_window[s_command_window_next];
	command_window_forget(s_command_window_next);
	record->used = true;
	record->outcome = outcome;
	(void)copy_string(record->device_id, sizeof(record->device_id),
			  device_id);
	if (long_id != NULL) {
		record->long_command_id = long_id;
	} else {
		memcpy(record->command_id, command_id, length + 1u);
	}
	if (outcome_keeps_response(outcome) && response_text != NULL) {
		/* The handler answers into one HQ_INTEGRATION_RESPONSE_MAX_BYTES
		 * buffer, which is the size of the record field: a longer answer
		 * cannot exist and would otherwise be a lie about the result. */
		(void)copy_string(record->response, sizeof(record->response),
				  response_text);
	}
	s_command_window_next =
		(s_command_window_next + 1u) % NODERED_COMMAND_WINDOW;
}

/**
 * Answer every deferred command that was not completed in time with `timeout`,
 * or with the completion held for it, and release it. The answer enters the
 * idempotency window like any result, so a redelivery does not execute the
 * command again.
 *
 * Without a session nothing expires: the answer would be lost, and the command
 * may have run with its completion still on the way. An answer the transport
 * refuses stays for the next call. A held completion that @p repeated_token
 * names is left to its caller, who is repeating it now. The caller holds the
 * pump lock.
 */
static void expire_pending_commands_locked(uintptr_t repeated_token)
{
	nodered_pending_command_t **link = &s_pending_commands;
	uint32_t now_ms;

	if (s_pending_commands == NULL || !integration_is_connected() ||
	    !mqtt_app_is_connected()) {
		return;
	}
	now_ms = uptime_ms();
	while (*link != NULL) {
		nodered_pending_command_t *pending = *link;

		if ((uint32_t)(now_ms - pending->deferred_ms) <
			    NODERED_DEFERRED_TIMEOUT_MS ||
		    (pending->held && pending->token == repeated_token)) {
			link = &pending->next;
			continue;
		}
		/* A completion that could not be sent is still the result. */
		nodered_command_outcome_t outcome =
			NODERED_COMMAND_OUTCOME_TIMEOUT;
		const char *response = NULL;

		if (pending->held) {
			outcome = pending->held_outcome;
			response = pending->held_response;
		} else {
			osal_log_warning(
				"[nodered] command %s not completed in time",
				pending->command_id);
		}
		bool sent = false;

		outcome = publish_command_outcome(
			pending->device_id, pending->name, pending->corr_id,
			outcome, response, &sent);
		if (!sent) {
			link = &pending->next;
			continue;
		}
		*link = pending->next;
		command_window_store(pending->device_id, pending->command_id,
				     outcome, response);
		free(pending);
	}
}

/**
 * A new session: a command without a completion gets a full deadline again,
 * because its caller could not report it while the session was down. A held
 * completion keeps its deadline, so an overdue one is published at once. The
 * caller holds the pump lock.
 */
static void restart_pending_deadlines_locked(void)
{
	nodered_pending_command_t *pending;

	for (pending = s_pending_commands; pending != NULL;
	     pending = pending->next) {
		if (!pending->held) {
			pending->deferred_ms = uptime_ms();
		}
	}
}

/**
 * Is the command of @p expires_at past its expiry?
 *
 * Before the first controller heartbeat the device has no wall clock, so the
 * expiry of a command cannot be decided and is not checked
 * (docs/ESCAPE_ROOM_POC.md §5.3).
 */
static bool command_is_expired(const cJSON *expires_at)
{
	nodered_clock_snapshot_t clock;

	/* A snapshot under the state lock: the heartbeat callback of the poll
	 * thread moves the wall clock while commands are being answered. */
	take_clock_snapshot(&clock);
	if (!clock.valid) {
		return false;
	}

	return expires_at->valuedouble < (double)snapshot_clock_ms(&clock);
}

/**
 * Dispatch one command envelope. The caller holds the pump lock from the
 * lookup of the addressed child through the handler invocation, so the
 * handler check, the device id and the handler itself cannot change during
 * the dispatch; the callback contract keeps the lock safe to hold (no
 * blocking, no integration-API re-entry).
 */
static void handle_command_message(const char *device_id, const char *name,
				   bool child_owner, const char *message,
				   size_t message_len)
{
	char response[HQ_INTEGRATION_RESPONSE_MAX_BYTES];
	hq_integration_command_t command;
	hq_integration_command_result_t result;
	nodered_command_outcome_t outcome;
	const cJSON *params = NULL;
	const cJSON *expires_at = NULL;
	const char *params_json = "{}";
	const char *command_id = NULL;
	const char *response_text = NULL;
	const char *error;
	const nodered_command_record_t *record;
	nodered_pending_command_t *pending;
	cJSON *root = NULL;
	char *params_printed = NULL;
	size_t name_length;

	/* A name longer than a handler can be given is an unknown command: it
	 * is answered below, after the envelope that carries its corr_id. */
	name_length = strlen(name);
	if (name_length == 0u) {
		return;
	}
	expire_pending_commands_locked(0u);

	s_command_corr_id[0] = '\0';
	/* See the heartbeat callback: an embedded NUL would make the JSON parser
	 * validate the prefix of the payload and drop the rest. */
	if (message != NULL && memchr(message, '\0', message_len) != NULL) {
		(void)publish_command_result(device_id, name, s_command_corr_id, false,
				       "malformed", "malformed command envelope",
				       NULL);
		return;
	}
	if (!copy_command_payload(message, message_len, s_command_payload,
				  sizeof(s_command_payload))) {
		(void)publish_command_result(device_id, name, s_command_corr_id, false,
				       "malformed", "command payload too large",
				       NULL);
		return;
	}

	root = cJSON_ParseWithOpts(s_command_payload, NULL, true);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		(void)publish_command_result(device_id, name, s_command_corr_id, false,
				       "malformed", "malformed command envelope",
				       NULL);
		return;
	}
	if (!extract_corr_id(root, s_command_corr_id,
			    sizeof(s_command_corr_id))) {
		cJSON_Delete(root);
		(void)publish_command_result(device_id, name, s_command_corr_id, false,
				       "malformed", "corr_id too long", NULL);
		return;
	}

	error = validate_command_envelope(root, &params, &command_id,
					  &expires_at);
	if (error != NULL) {
		cJSON_Delete(root);
		(void)publish_command_result(device_id, name, s_command_corr_id, false,
				       "malformed", error, NULL);
		return;
	}

	/* A command the window still holds is answered from the stored result
	 * and never reaches the handler again: QoS 1 delivers a command twice.
	 * The duplicate is checked before the expiry, so a redelivery of a
	 * command that has run is answered with what the device did. The window
	 * is keyed by device too: a child is its own device. */
	record = command_window_find(device_id, command_id);
	if (record != NULL) {
		(void)publish_command_outcome(device_id, name, s_command_corr_id,
					      record->outcome,
					      record->response, NULL);
		cJSON_Delete(root);
		return;
	}
	/* A redelivery of a command still being executed is not delivered again.
	 * Its original deferred result answers the command when execution ends. */
	if (pending_command_find_id(device_id, command_id) != NULL) {
		cJSON_Delete(root);
		return;
	}

	if (command_is_expired(expires_at)) {
		osal_log_warning("[nodered] command %s arrived after its "
				 "expires_at",
				 command_id);
		outcome = publish_command_outcome(
			device_id, name, s_command_corr_id,
			NODERED_COMMAND_OUTCOME_EXPIRED, NULL, NULL);
		command_window_store(device_id, command_id, outcome, NULL);
		cJSON_Delete(root);
		return;
	}

	if (params != NULL) {
		params_printed = cJSON_PrintUnformatted(params);
		if (params_printed == NULL) {
			cJSON_Delete(root);
			(void)publish_command_result(device_id, name,
					       s_command_corr_id, false,
					       "malformed",
					       "command params unavailable",
					       NULL);
			return;
		}
		params_json = params_printed;
	}

	if (name_length > HQ_INTEGRATION_COMMAND_NAME_MAX_LEN ||
	    (child_owner ? s_integration.child_handler == NULL :
			   s_integration.command_handler == NULL)) {
		outcome = publish_command_outcome(
			device_id, name, s_command_corr_id,
			NODERED_COMMAND_OUTCOME_UNKNOWN_COMMAND, NULL, NULL);
		command_window_store(device_id, command_id, outcome, NULL);
		cJSON_free(params_printed);
		cJSON_Delete(root);
		return;
	}

	pending = pending_command_new(device_id, name, s_command_corr_id,
				      command_id);
	memset(&command, 0, sizeof(command));
	command.name = name;
	command.payload_json = params_json;
	command.request_id = 0;
	command.defer_token =
		pending != NULL ? (void *)pending->token : NULL;
	memset(response, 0, sizeof(response));

	state_lock();
	s_integration.received_commands++;
	state_unlock();
	if (child_owner) {
		result = s_integration.child_handler(
			device_id, &command, response, sizeof(response),
			s_integration.child_user_data);
	} else {
		result = s_integration.command_handler(
			&command, response, sizeof(response),
			s_integration.command_user_data);
	}

	if (result == HQ_INTEGRATION_COMMAND_DEFERRED && pending != NULL) {
		pending->deferred_ms = uptime_ms();
		pending->next = s_pending_commands;
		s_pending_commands = pending;
	} else {
		outcome = result == HQ_INTEGRATION_COMMAND_DEFERRED ?
				  NODERED_COMMAND_OUTCOME_NO_RESOURCE :
				  NODERED_COMMAND_OUTCOME_UNKNOWN_COMMAND;
		if (result == HQ_INTEGRATION_COMMAND_ACCEPTED ||
		    result == HQ_INTEGRATION_COMMAND_REJECTED) {
			outcome = result == HQ_INTEGRATION_COMMAND_ACCEPTED ?
					  NODERED_COMMAND_OUTCOME_OK :
					  NODERED_COMMAND_OUTCOME_REJECTED;
			response_text = response;
		}

		outcome = publish_command_outcome(device_id, name, s_command_corr_id,
						  outcome, response_text,
						  NULL);
		command_window_store(device_id, command_id, outcome, response_text);
		free(pending);
	}

	cJSON_free(params_printed);
	cJSON_Delete(root);
}

static void nodered_integration_on_message(const char *topic,
					   const char *message,
					   size_t message_len)
{
	const char *name = NULL;

	if (!match_command_topic(topic, &name)) {
		return;
	}
	pump_lock();
	handle_command_message(s_integration.integration_id, name, false,
			       message, message_len);
	pump_unlock();
}

static void nodered_integration_on_child_message(const char *topic,
						 const char *message,
						 size_t message_len)
{
	char child_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char device_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	const char *name = NULL;
	nodered_child_t *child;

	if (!match_child_command_topic(topic, child_id, sizeof(child_id),
				       &name)) {
		return;
	}

	pump_lock();
	child = find_child(child_id);
	if (child == NULL) {
		pump_unlock();
		return;
	}
	(void)copy_string(device_id, sizeof(device_id), child->id);
	handle_command_message(device_id, name, true, message, message_len);
	pump_unlock();
}

/* ------------------------------------------------------------------------- */
/* Controller heartbeat                                                      */
/* ------------------------------------------------------------------------- */

static bool heartbeat_member_is_known(const char *name)
{
	return strcmp(name, "v") == 0 || strcmp(name, "ts") == 0 ||
	       strcmp(name, "seq") == 0 || strcmp(name, "gm_id") == 0;
}

/**
 * Validate a heartbeat_payload document of the contract.
 *
 * `v` is the schema version, `ts` the controller wall clock and `seq` its
 * sequence number; `gm_id` is the optional controller identifier. An invalid
 * heartbeat is ignored: it must not move the wall clock or reach the handler.
 */
static bool parse_heartbeat_payload(const char *payload, uint64_t *ts_out,
				    uint32_t *seq_out)
{
	const cJSON *v;
	const cJSON *ts;
	const cJSON *seq;
	const cJSON *gm_id;
	const cJSON *member;
	cJSON *root;

	root = cJSON_ParseWithOpts(payload, NULL, true);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		return false;
	}

	v = cJSON_GetObjectItemCaseSensitive(root, "v");
	if (!number_is_integer(v) || v->valuedouble != 1.0) {
		cJSON_Delete(root);
		return false;
	}

	ts = cJSON_GetObjectItemCaseSensitive(root, "ts");
	if (!number_is_integer(ts) || ts->valuedouble < 0.0) {
		cJSON_Delete(root);
		return false;
	}

	seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
	if (!number_is_integer(seq) || seq->valuedouble < 0.0 ||
	    seq->valuedouble > 4294967295.0) {
		cJSON_Delete(root);
		return false;
	}

	gm_id = cJSON_GetObjectItemCaseSensitive(root, "gm_id");
	if (gm_id != NULL &&
	    (!cJSON_IsString(gm_id) || gm_id->valuestring == NULL)) {
		cJSON_Delete(root);
		return false;
	}

	for (member = root->child; member != NULL; member = member->next) {
		if (member->string == NULL ||
		    !heartbeat_member_is_known(member->string)) {
			cJSON_Delete(root);
			return false;
		}
	}

	if (ts_out != NULL) {
		*ts_out = (uint64_t)ts->valuedouble;
	}
	if (seq_out != NULL) {
		*seq_out = (uint32_t)seq->valuedouble;
	}
	cJSON_Delete(root);
	return true;
}

static void
nodered_integration_on_heartbeat_message(const char *topic,
					 const char *message,
					 size_t message_len)
{
	uint64_t ts_ms = 0;
	uint32_t seq = 0;

	if (topic == NULL || s_integration.heartbeat_topic[0] == '\0' ||
	    strcmp(topic, s_integration.heartbeat_topic) != 0) {
		return;
	}
	/* The JSON parser works on a NUL-terminated string: a payload with an
	 * embedded NUL would be validated on its prefix and its tail silently
	 * dropped, so such a payload is malformed as a whole. */
	if (message != NULL && memchr(message, '\0', message_len) != NULL) {
		osal_log_warning("[nodered] malformed controller heartbeat");
		return;
	}
	if (!copy_command_payload(message, message_len, s_heartbeat_payload,
				  sizeof(s_heartbeat_payload))) {
		osal_log_warning("[nodered] heartbeat payload too large");
		return;
	}
	if (!parse_heartbeat_payload(s_heartbeat_payload, &ts_ms, &seq)) {
		osal_log_warning("[nodered] malformed controller heartbeat");
		return;
	}

	nodered_integration_note_controller_heartbeat(ts_ms);
	heartbeat_lock();
	s_in_heartbeat_dispatch = true;
	for (size_t index = 0u;
	     index < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX; index++) {
		hq_integration_heartbeat_fn_t handler;
		void *user_data;

		/* The pair is read as one, and the call is made unlocked. */
		state_lock();
		handler = s_integration.heartbeat_handlers[index];
		user_data = s_integration.heartbeat_user_data[index];
		state_unlock();

		if (handler != NULL) {
			handler(ts_ms, seq, user_data);
		}
	}
	s_in_heartbeat_dispatch = false;
	heartbeat_unlock();
}

static bool ensure_heartbeat_subscription(void)
{
	if (s_integration.heartbeat_subscribed) {
		return true;
	}
	if (s_integration.heartbeat_topic[0] == '\0') {
		return false;
	}
	if (!mqtt_app_subscribe_persistent(
		    s_integration.heartbeat_topic, NODERED_HEARTBEAT_QOS,
		    nodered_integration_on_heartbeat_message)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		osal_log_warning("[nodered] heartbeat subscription failed");
		return false;
	}
	s_integration.heartbeat_subscribed = true;
	return true;
}

static void drop_heartbeat_subscription(void)
{
	if (!s_integration.heartbeat_subscribed) {
		return;
	}
	(void)mqtt_app_unsubscribe_persistent(s_integration.heartbeat_topic);
	s_integration.heartbeat_subscribed = false;
}

static bool ensure_command_subscription(void)
{
	if (s_integration.command_subscribed) {
		return true;
	}
	if (s_integration.command_filter[0] == '\0') {
		return false;
	}
	if (!mqtt_app_subscribe_persistent(s_integration.command_filter,
					   NODERED_COMMAND_QOS,
					   nodered_integration_on_message)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		osal_log_warning("[nodered] command subscription failed");
		return false;
	}
	s_integration.command_subscribed = true;
	return true;
}

static void drop_command_subscription(void)
{
	if (!s_integration.command_subscribed) {
		return;
	}
	(void)mqtt_app_unsubscribe_persistent(s_integration.command_filter);
	s_integration.command_subscribed = false;
}

/** The flag is read by hq_integration_status() under the state lock. */
static void set_child_subscribed(nodered_child_t *child, bool subscribed)
{
	state_lock();
	child->command_subscribed = subscribed;
	state_unlock();
}

/** Subscribe the commands of one child. The caller holds the pump lock. */
static bool ensure_child_command_subscription(nodered_child_t *child)
{
	char filter[NODERED_TOPIC_MAX_LEN];

	if (child->command_subscribed) {
		return true;
	}
	if (!build_child_topic(child->id, "cmd/+", filter, sizeof(filter))) {
		return false;
	}
	if (!mqtt_app_subscribe_persistent(filter, NODERED_COMMAND_QOS,
					   nodered_integration_on_child_message)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		osal_log_warning("[nodered] command subscription of %s failed",
				 child->id);
		return false;
	}
	set_child_subscribed(child, true);
	return true;
}

static void drop_child_command_subscription(nodered_child_t *child)
{
	char filter[NODERED_TOPIC_MAX_LEN];

	if (!child->command_subscribed ||
	    !build_child_topic(child->id, "cmd/+", filter, sizeof(filter))) {
		return;
	}
	(void)mqtt_app_unsubscribe_persistent(filter);
	set_child_subscribed(child, false);
}

/** Subscribe the commands of every child. The caller holds the pump lock. */
static bool ensure_children_command_subscriptions(void)
{
	bool complete = true;

	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		nodered_child_t *child = &s_integration.children[index];

		if (child->used && !child->removing &&
		    !ensure_child_command_subscription(child)) {
			complete = false;
		}
	}
	return complete;
}

static void drop_children_command_subscriptions(void)
{
	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		drop_child_command_subscription(&s_integration.children[index]);
	}
}

/* ------------------------------------------------------------------------- */
/* Transport callbacks                                                       */
/* ------------------------------------------------------------------------- */

/**
 * Every (re)connect announces the device: `meta` first (a consumer learns what
 * the device is before anything it says changes), then `availability` = online,
 * then the last state document, so a consumer that was not listening during the
 * session rebuilds its view from the retained messages
 * (docs/ESCAPE_ROOM_POC.md §5.1). Every child is announced after the device
 * with the same documents and its own availability: the broker last will marks
 * the gateway offline only, so the children's availability has to be
 * republished here.
 */
static void nodered_integration_on_connect(void)
{
	/* The announcements are posted through the pending pump: every publish
	 * is queued on the transport poll thread this callback runs on, and its
	 * bounded command queue cannot drain until the callback returns. What
	 * did not fit stays pending and is retried by the periodic retry timer
	 * (and the next API call), so no document waits for another reconnect.
	 * The pending flags, the queueing and the flush run under the pump lock
	 * like every other mutation plus flush of the announcement state. */
	pump_lock();

	restart_pending_deadlines_locked();

	/* The session starts here: the transport callbacks read this state under
	 * the same lock. */
	state_lock();
	s_integration.connected = true;
	s_integration.meta_published = false;
	s_integration.last_error = 0;
	s_integration.connects++;
	s_integration.pending_gateway_meta = true;
	s_integration.pending_gateway_availability = true;
	s_integration.pending_gateway_state =
		s_integration.last_state[0] != '\0';
	state_unlock();

	osal_log_info("[nodered] connected to %s", s_integration.endpoint);

	queue_children_announcements();
	(void)flush_pending_announcements_locked();

	/* A persistent subscription is replayed by the transport on every
	 * connect; this retries a registration that failed while the handler was
	 * already registered. The handler pointers and the child subscription
	 * belong to the pump-critical state. */
	if ((s_integration.command_handler != NULL ||
	     s_integration.child_handler != NULL) &&
	    !s_integration.command_subscribed) {
		(void)ensure_command_subscription();
	}
	if (s_integration.child_handler != NULL) {
		(void)ensure_children_command_subscriptions();
	}
	pump_unlock();

	if (s_integration.room_id[0] != '\0' &&
	    !s_integration.heartbeat_subscribed) {
		(void)ensure_heartbeat_subscription();
	}
}

static void nodered_integration_on_disconnect(mqtt_disconnect_reason_t reason)
{
	(void)reason;

	state_lock();
	s_integration.connected = false;
	s_integration.meta_published = false;
	state_unlock();

	osal_log_info("[nodered] disconnected from %s", s_integration.endpoint);
}

static void
nodered_integration_on_connect_failure(mqtt_connect_failure_reason_t reason)
{
	set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);

	osal_log_warning("[nodered] connect to %s failed (reason=%d)",
			 s_integration.endpoint, (int)reason);
}

/* ------------------------------------------------------------------------- */
/* hq_integration.h implementation                                           */
/* ------------------------------------------------------------------------- */

hq_integration_result_t
hq_integration_init(const hq_integration_config_t *config)
{
	mqtt_connection_policy_t policy;
	const char *device_name;
	const char *site_id;

	if (config == NULL || is_blank(config->endpoint) ||
	    is_blank(config->integration_id)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (s_integration.initialized) {
		return HQ_INTEGRATION_ERR_ALREADY_INITIALIZED;
	}

	if (!endpoint_is_supported(config->endpoint)) {
		osal_log_error("[nodered] unsupported endpoint '%s'",
			       config->endpoint);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* The transport buffers are MQTT_CONFIG_STR_SIZE including the NUL: a
	 * longer endpoint or credential would be truncated silently and connect
	 * to a different broker or authenticate with another password. */
	if (strlen(config->endpoint) >= MQTT_CONFIG_STR_SIZE ||
	    (!is_blank(config->credential) &&
	     strlen(config->credential) >= MQTT_CONFIG_STR_SIZE)) {
		osal_log_error("[nodered] endpoint or credential exceeds the "
			       "transport limit");
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* A plaintext session cannot use a CA or a client identity; a caller that
	 * passes one has a misconfiguration, not a no-op. */
	if (tls_material_given(config)) {
		osal_log_error("[nodered] TLS material on a plaintext endpoint");
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!topic_id_is_valid(config->integration_id)) {
		osal_log_error("[nodered] unusable device id '%s'",
			       config->integration_id);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	site_id = is_blank(config->site_id) ? NODERED_DEFAULT_SITE_ID :
					      config->site_id;
	if (!topic_id_is_valid(site_id)) {
		osal_log_error("[nodered] unusable site id '%s'", site_id);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!is_blank(config->room_id) && !topic_id_is_valid(config->room_id)) {
		osal_log_error("[nodered] unusable room id '%s'",
			       config->room_id);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!meta_entities_are_valid(config->meta_entities_json)) {
		osal_log_error("[nodered] meta entities are not a JSON array");
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* The lock the session state is shared through: it exists before the
	 * transport can report a connection. */
	if (!s_state_lock_created) {
		if (osal_mutex_create(&s_state_lock, "nodered_state") !=
		    OSAL_SUCCESS) {
			osal_log_error("[nodered] state lock not created");
			return HQ_INTEGRATION_ERR_NO_RESOURCE;
		}
		s_state_lock_created = true;
	}

	/* The pump lock exists before the transport can report a connection too:
	 * the connect callback flushes through it (see s_pump_lock). */
	if (!s_pump_lock_created) {
		if (osal_mutex_create(&s_pump_lock, "nodered_pump") !=
		    OSAL_SUCCESS) {
			osal_log_error("[nodered] pump lock not created");
			return HQ_INTEGRATION_ERR_NO_RESOURCE;
		}
		s_pump_lock_created = true;
	}

	if (!s_event_lock_created) {
		if (osal_mutex_create(&s_event_lock, "nodered_event") !=
		    OSAL_SUCCESS) {
			osal_log_error("[nodered] event lock not created");
			return HQ_INTEGRATION_ERR_NO_RESOURCE;
		}
		s_event_lock_created = true;
	}

	if (!s_heartbeat_lock_created) {
		if (osal_mutex_create(&s_heartbeat_lock, "nodered_hb") !=
		    OSAL_SUCCESS) {
			osal_log_error("[nodered] heartbeat lock not created");
			return HQ_INTEGRATION_ERR_NO_RESOURCE;
		}
		s_heartbeat_lock_created = true;
	}

	reset_state();

	device_name = is_blank(config->device_name) ? config->integration_id :
						      config->device_name;
	if (!copy_string(s_integration.endpoint, sizeof(s_integration.endpoint),
			 config->endpoint) ||
	    !copy_string(s_integration.integration_id,
			 sizeof(s_integration.integration_id),
			 config->integration_id) ||
	    !copy_string(s_integration.credential,
			 sizeof(s_integration.credential),
			 config->credential) ||
	    !copy_string(s_integration.device_name,
			 sizeof(s_integration.device_name), device_name) ||
	    !copy_string(s_integration.site_id, sizeof(s_integration.site_id),
			 site_id) ||
	    !copy_string(s_integration.room_id, sizeof(s_integration.room_id),
			 config->room_id) ||
	    !copy_string(s_integration.device_type,
			 sizeof(s_integration.device_type),
			 config->device_type) ||
	    !copy_string(s_integration.contract_rev,
			 sizeof(s_integration.contract_rev),
			 config->contract_rev) ||
	    !copy_string(s_integration.fw_version,
			 sizeof(s_integration.fw_version),
			 config->fw_version) ||
	    !copy_string(s_integration.meta_entities_json,
			 sizeof(s_integration.meta_entities_json),
			 config->meta_entities_json)) {
		osal_log_error("[nodered] configuration value too long");
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!build_topics()) {
		osal_log_error("[nodered] topic namespace of '%s' is not usable",
			       s_integration.integration_id);
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* Broker session: the integration id is both the MQTT client id and the
	 * user name (hq_integration.h), the credential is the password. */
	if (!configure_transport()) {
		osal_log_error("[nodered] transport configuration rejected");
		reset_state();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	memset(&policy, 0, sizeof(policy));
	policy.keepalive_sec = config->keepalive_sec != 0u ?
				       config->keepalive_sec :
				       NODERED_DEFAULT_KEEPALIVE_SEC;
	policy.reconnect_initial_delay_ms =
		NODERED_DEFAULT_RECONNECT_INITIAL_DELAY_MS;
	policy.reconnect_max_delay_ms = NODERED_DEFAULT_RECONNECT_MAX_DELAY_MS;
	policy.reconnect_exponential_backoff = false;
	mqtt_app_set_connection_policy(&policy);

	mqtt_app_set_connect_callback(nodered_integration_on_connect);
	mqtt_app_set_disconnect_callback(nodered_integration_on_disconnect);
	mqtt_app_set_connect_failure_callback(
		nodered_integration_on_connect_failure);

	/* The availability will belongs to the session this init is about to
	 * start, so it is registered before mqtt_app_init() (a CONNECT property,
	 * see register_availability_will()). Without the will an unclean loss of
	 * the session would leave the device online forever, so a rejected will
	 * fails the init instead of starting a session without one. */
	if (!register_availability_will()) {
		mqtt_app_set_connect_callback(NULL);
		mqtt_app_set_disconnect_callback(NULL);
		mqtt_app_set_connect_failure_callback(NULL);
		reset_state();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	if (s_integration.room_id[0] != '\0' &&
	    !ensure_heartbeat_subscription()) {
		mqtt_app_set_connect_callback(NULL);
		mqtt_app_set_disconnect_callback(NULL);
		mqtt_app_set_connect_failure_callback(NULL);
		(void)mqtt_app_set_will(NULL);
		reset_state();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	/* The transport may report the connection synchronously (a mock or an
	 * already open session), so the state is initialized before the start. */
	const uint32_t boot_id = s_random_source();

	state_lock();
	s_integration.initialized = true;
	s_integration.last_error = 0;
	/* The boot id of this session: it is the half of the `event_id` that
	 * tells this start of the device from the previous one. */
	s_integration.boot_id = boot_id;
	state_unlock();
	/* The transport may report the connection from mqtt_app_init() itself
	 * (the connect callback), so the lock is not held across it. */
	mqtt_app_init();
	s_integration.mqtt_started = true;
	state_lock();
	s_integration.connected = mqtt_app_is_connected();
	state_unlock();
	start_health_timer();
	start_pending_retry_timer();

	osal_log_info("[nodered] initialized (id=%s, site=%s, endpoint=%s)",
		      s_integration.integration_id, s_integration.site_id,
		      s_integration.endpoint);
	return HQ_INTEGRATION_OK;
}

void hq_integration_deinit(void)
{
	bool connected = false;

	/* The timer publishes on its own thread and the session state it reads
	 * is about to end: stop it and wait out a publication in flight before
	 * anything is torn down. A refused delete leaves the timer (and the
	 * session) alive, because no state a caller could observe may say
	 * "delete failed, session gone anyway". */
	if (!stop_health_timer()) {
		return;
	}

	/* Same for the deferred retry of the pending announcements: it hands
	 * publications to the transport on its own thread. */
	if (!delete_pending_retry_timer()) {
		return;
	}
	stop_pending_retry_worker();

	if (s_integration.initialized && s_integration.mqtt_started) {
		/* A pending removal still has to put its cleanup on the wire before
		 * the session ends; this last flush is not deferred - the retry
		 * timer is already deleted and the session is ending. */
		(void)flush_pending_announcements();
		/* The clean half of the availability contract: the DISCONNECT the
		 * transport sends suppresses the will, so the shutdown reports
		 * `offline` itself. */
		(void)publish_availability(NODERED_AVAILABILITY_OFFLINE);
		/* The children have no broker last will of their own: the clean
		 * shutdown marks every child offline so none stays available
		 * after the gateway is gone. The child table is walked under the
		 * pump lock like every other reader and writer. */
		pump_lock();
		for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX;
		     index++) {
			nodered_child_t *child = &s_integration.children[index];

			if (child->used && !child->removing) {
				child->online = false;
				(void)publish_child_availability_message(
					child, NODERED_AVAILABILITY_OFFLINE);
			}
		}
		pump_unlock();
		/* The connection is read under the state lock: a disconnect the
		 * transport reports from its own thread moves it. */
		state_lock();
		connected = s_integration.connected;
		state_unlock();
		/* Give the transport its bounded flush window; see
		 * NODERED_OFFLINE_FLUSH_MS. */
		if (connected) {
			(void)osal_task_delay_ms(NODERED_OFFLINE_FLUSH_MS);
		}
		/* The persistent subscriptions are consumer-owned state that
		 * survives mqtt_app_deinit() as well: they are removed before the
		 * session ends so a later session never inherits the command
		 * filter or the room heartbeat topic. */
		pump_lock();
		drop_command_subscription();
		drop_children_command_subscriptions();
		pump_unlock();
		drop_heartbeat_subscription();
		/* The will is consumer-owned state that survives mqtt_app_deinit(),
		 * so it is cleared here: a later session must not inherit this
		 * availability topic, which would report a foreign device offline. */
		(void)mqtt_app_set_will(NULL);
		mqtt_app_deinit();
	}

	/* No other thread reads the state the lock protected anymore - the
	 * transport is stopped: it goes with the session. The lock itself stays:
	 * a callback that was preempted on its way into state_lock() may still
	 * take it after this deinit returned, so the handle must remain valid
	 * (see the note at s_state_lock). */
	pump_lock();
	state_lock();
	reset_state();
	state_unlock();
	pump_unlock();
}

static void count_published_state(void)
{
	state_lock();
	s_integration.published_states++;
	state_unlock();
}

hq_integration_result_t hq_integration_publish_state(const char *state_json)
{
	hq_integration_result_t built;
	bool connected;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (state_json == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* A snapshot of the connection, not a read beside it: the transport
	 * reports it from its own thread. */
	state_lock();
	connected = s_integration.connected;
	state_unlock();
	if (!connected || !mqtt_app_is_connected()) {
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	/* The last state document and its publication are one pump operation,
	 * like the child state: the retry timer must not republish the document
	 * beside the rewrite of it here. */
	pump_lock();
	(void)flush_pending_announcements_locked();

	built = build_state_payload(state_json, s_integration.last_state,
				    sizeof(s_integration.last_state));
	if (built != HQ_INTEGRATION_OK) {
		pump_unlock();
		set_last_error(built);
		return built;
	}

	/* The document is the state of the device even when the publication
	 * failed: the reconnect that follows sends it again, and a later API
	 * call flushes it while the session is still up. */
	if (!publish_retained(s_integration.state_topic,
			      s_integration.last_state)) {
		state_lock();
		s_integration.pending_gateway_state = true;
		state_unlock();
		pump_unlock();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	pump_unlock();

	count_published_state();
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	(void)flush_pending_announcements();
	pump_lock();
	if (handler == NULL) {
		state_lock();
		s_integration.command_handler = NULL;
		s_integration.command_user_data = NULL;
		state_unlock();
		/* The child handler keeps it: a command of the gateway is then
		 * still answered (`unknown_command`). */
		if (s_integration.child_handler == NULL) {
			drop_command_subscription();
		}
		pump_unlock();
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}

	state_lock();
	s_integration.command_handler = handler;
	s_integration.command_user_data = user_data;
	state_unlock();
	if (!ensure_command_subscription()) {
		/* The handler stays registered; the next connection event retries
		 * the subscription. */
		pump_unlock();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	pump_unlock();

	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

/*
 * Keep a completion that could not be sent: the token stays valid and the
 * deadline starts again, so the caller can repeat the call. Without a repeat
 * the deadline publishes this completion instead of `timeout`.
 */
static void hold_completion(nodered_pending_command_t *pending,
			    nodered_command_outcome_t outcome,
			    const char *response_json)
{
	pending->held = true;
	pending->held_outcome = outcome;
	(void)snprintf(pending->held_response, sizeof(pending->held_response),
		       "%s", response_json != NULL ? response_json : "");
	pending->deferred_ms = uptime_ms();
}

hq_integration_result_t hq_integration_publish_deferred_result(
	void *defer_token, hq_integration_command_result_t result,
	const char *response_json)
{
	nodered_pending_command_t *pending;
	nodered_pending_command_t *previous = NULL;
	nodered_command_outcome_t outcome;
	nodered_command_outcome_t published;
	hq_integration_result_t status;
	bool sent = false;

	if (defer_token == NULL ||
	    (result != HQ_INTEGRATION_COMMAND_ACCEPTED &&
	     result != HQ_INTEGRATION_COMMAND_REJECTED) ||
	    (response_json != NULL &&
	     strlen(response_json) >= HQ_INTEGRATION_RESPONSE_MAX_BYTES)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	pump_lock();
	if (!s_integration.initialized) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	/* A completion that comes too late finds its command answered. */
	expire_pending_commands_locked((uintptr_t)defer_token);
	pending = s_pending_commands;
	while (pending != NULL && pending->token != (uintptr_t)defer_token) {
		previous = pending;
		pending = pending->next;
	}
	if (pending == NULL) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	outcome = result == HQ_INTEGRATION_COMMAND_ACCEPTED ?
			  NODERED_COMMAND_OUTCOME_OK :
			  NODERED_COMMAND_OUTCOME_REJECTED;
	/* The client accepts and then drops a publish without a session. */
	if (!integration_is_connected() || !mqtt_app_is_connected()) {
		hold_completion(pending, outcome, response_json);
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		pump_unlock();
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}
	set_last_error(0);
	published = publish_command_outcome(pending->device_id, pending->name,
					    pending->corr_id, outcome,
					    response_json, &sent);
	if (!sent) {
		hold_completion(pending, outcome, response_json);
		pump_unlock();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	if (previous == NULL) {
		s_pending_commands = pending->next;
	} else {
		previous->next = pending->next;
	}
	command_window_store(pending->device_id, pending->command_id, published,
			     response_json);
	free(pending);
	state_lock();
	status = (hq_integration_result_t)s_integration.last_error;
	state_unlock();
	pump_unlock();
	return status;
}

hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	(void)flush_pending_announcements();
	if (!identifier_is_valid(entity, HQ_INTEGRATION_ENTITY_ID_MAX_LEN) ||
	    !identifier_is_valid(name, NODERED_EVENT_NAME_MAX_LEN)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	event_lock();
	const hq_integration_result_t result = publish_event_document(
		s_integration.event_topic, &s_integration.event_seq, entity,
		name, data_json);
	event_unlock();
	return result;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	size_t slot = HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	(void)flush_pending_announcements();
	if (handler == NULL) {
		state_lock();
		memset(s_integration.heartbeat_handlers, 0,
		       sizeof(s_integration.heartbeat_handlers));
		memset(s_integration.heartbeat_user_data, 0,
		       sizeof(s_integration.heartbeat_user_data));
		state_unlock();
		wait_for_heartbeat_dispatch();
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}
	/* The subscription is a transport call: it is made before the table is
	 * locked. */
	if (s_integration.room_id[0] != '\0' &&
	    !ensure_heartbeat_subscription()) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	/* The search and the write are one step: two registrations never take
	 * the same free slot. */
	state_lock();
	for (size_t index = 0u;
	     index < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX; index++) {
		if (s_integration.heartbeat_handlers[index] == handler &&
		    s_integration.heartbeat_user_data[index] == user_data) {
			slot = index;
			break;
		}
		if (slot == HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX &&
		    s_integration.heartbeat_handlers[index] == NULL) {
			slot = index;
		}
	}
	if (slot < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX) {
		s_integration.heartbeat_handlers[slot] = handler;
		s_integration.heartbeat_user_data[slot] = user_data;
	}
	state_unlock();
	if (slot == HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX) {
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_off_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
					void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}
	if (handler == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	state_lock();
	for (size_t index = 0u;
	     index < HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX; index++) {
		if (s_integration.heartbeat_handlers[index] == handler &&
		    s_integration.heartbeat_user_data[index] == user_data) {
			s_integration.heartbeat_handlers[index] = NULL;
			s_integration.heartbeat_user_data[index] = NULL;
			break;
		}
	}
	state_unlock();
	/* Also when the pair was not found: another thread may have just removed
	 * it while its call is still running. */
	wait_for_heartbeat_dispatch();
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child)
{
	nodered_child_t *slot = NULL;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (child == NULL || !topic_id_is_valid(child->id) ||
	    strlen(child->id) > HQ_INTEGRATION_ID_MAX_LEN ||
	    strcmp(child->id, s_integration.integration_id) == 0 ||
	    is_blank(child->name) ||
	    strlen(child->name) > HQ_INTEGRATION_NAME_MAX_LEN ||
	    child->entity_count > HQ_INTEGRATION_ENTITIES_MAX ||
	    (child->entity_count > 0u && child->entities == NULL)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if ((child->device_type != NULL &&
	     strlen(child->device_type) > HQ_INTEGRATION_NAME_MAX_LEN) ||
	    (child->contract_rev != NULL &&
	     strlen(child->contract_rev) > NODERED_CONTRACT_REV_MAX_LEN) ||
	    (child->fw_version != NULL &&
	     strlen(child->fw_version) > HQ_INTEGRATION_NAME_MAX_LEN) ||
	    (child->meta_entities_json != NULL &&
	     strlen(child->meta_entities_json) >=
		     NODERED_META_ENTITIES_MAX_BYTES) ||
	    !meta_entities_are_valid(child->meta_entities_json)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* The duplicate check, the slot search, the initialization and the
	 * announcement run under the pump lock: the retry timer neither flushes a
	 * half-initialized slot nor completes a removal that frees this slot in
	 * between. */
	pump_lock();
	/* A tombstone whose cleanup is all queued only awaits the PUBACKs: the
	 * same child may come back into its slot, and what it announces replaces
	 * what may not have been cleared. */
	slot = find_child_slot(child->id);
	if (slot != NULL && (!slot->removing || slot->pending != 0u)) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	const bool revived = slot != NULL;

	for (size_t index = 0;
	     index < HQ_INTEGRATION_CHILDREN_MAX && slot == NULL; index++) {
		if (!s_integration.children[index].used) {
			slot = &s_integration.children[index];
			break;
		}
	}
	if (slot == NULL) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}

	clear_child_slot(slot);
	slot->stale_state = revived;
	(void)copy_string(slot->id, sizeof(slot->id), child->id);
	(void)copy_string(slot->name, sizeof(slot->name), child->name);
	(void)copy_string(slot->device_type, sizeof(slot->device_type),
			  child->device_type);
	(void)copy_string(slot->contract_rev, sizeof(slot->contract_rev),
			  child->contract_rev);
	(void)copy_string(slot->fw_version, sizeof(slot->fw_version),
			  child->fw_version);
	(void)copy_string(slot->meta_entities_json,
			  sizeof(slot->meta_entities_json),
			  child->meta_entities_json);
	slot->unsupported = child->unsupported;
	slot->revision_mismatch = child->revision_mismatch;
	slot->used = true;
	slot->online = false;

	set_last_error(0);
	/* Subscribed before the announcement, so a consumer that has seen the
	 * child can already command it.  A failure is retried on connect. */
	if (s_integration.child_handler != NULL) {
		(void)ensure_child_command_subscription(slot);
	}
	/* The announcement may not fit the bounded transport queue; it stays
	 * pending and is retried by the periodic retry timer (and the next API
	 * call or reconnect). */
	queue_child_announcement(slot);
	(void)flush_pending_announcements_locked();
	pump_unlock();
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	nodered_child_t *child;
	bool complete;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	/* The lookup, the tombstone marking, the ordered cleanup and the slot
	 * memset are one pump transaction: the retry timer cannot publish the
	 * cleanup beside the marking, clear a flag of a cleanup it never ran or
	 * reuse the slot while the caller still holds its pointer. */
	pump_lock();
	child = find_child(device_id);
	if (child == NULL) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* The child is logically gone at once, but its record stays as a
	 * tombstone until the broker acknowledged every retained clear. A removal during a disconnect (or when the command
	 * queue is full) is finished by the retry timer, the next connect or
	 * the next API call. An event of the removed child that the transport
	 * still refused is dropped with the child: a tombstone publishes its
	 * cleanup and nothing else. */
	child->removing = true;
	child->online = false;
	drop_child_command_subscription(child);
	discard_child_pending_events(child);
	child->pending = NODERED_CHILD_REMOVAL;

	set_last_error(0);
	(void)flush_pending_announcements_locked();

	complete = !(child->used && child->removing && child->pending != 0u);
	pump_unlock();
	if (complete) {
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}
	if (!integration_is_connected()) {
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}
	set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
	return HQ_INTEGRATION_ERR_TRANSPORT;
}

hq_integration_result_t hq_integration_set_child_online(const char *device_id,
							bool online)
{
	nodered_child_t *child;
	bool availability_pending;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	/* The lookup, the availability update and its flush are one pump
	 * operation: the retry timer must neither publish `online` beside this
	 * update nor clear the pending flag of an `offline` it never published. */
	pump_lock();
	child = find_child(device_id);
	if (child == NULL) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	child->online = online;
	child->pending |= NODERED_CHILD_PENDING_AVAILABILITY;
	(void)flush_pending_announcements_locked();

	availability_pending =
		(child->pending & NODERED_CHILD_PENDING_AVAILABILITY) != 0u;
	pump_unlock();
	if (integration_is_connected() && availability_pending) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id,
				   const char *state_json)
{
	nodered_child_t *child;
	hq_integration_result_t built;
	char topic[NODERED_TOPIC_MAX_LEN];

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	/* The lookup, the last state document and its publication are one pump
	 * operation: the retry timer must not publish the old document beside the
	 * rewrite of it here or free the slot while it is being used. */
	pump_lock();
	child = find_child(device_id);
	if (child == NULL || state_json == NULL) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!integration_is_connected() || !mqtt_app_is_connected()) {
		pump_unlock();
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	(void)flush_pending_announcements_locked();

	built = build_state_payload(state_json, child->last_state,
				    sizeof(child->last_state));
	if (built != HQ_INTEGRATION_OK) {
		pump_unlock();
		set_last_error(built);
		return built;
	}

	if (!build_child_topic(child->id, "state", topic, sizeof(topic))) {
		pump_unlock();
		set_last_error(HQ_INTEGRATION_ERR_INVALID_ARGUMENT);
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	if (!publish_retained(topic, child->last_state)) {
		child->pending |= NODERED_CHILD_PENDING_STATE;
		pump_unlock();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	pump_unlock();

	count_published_state();
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json)
{
	nodered_child_t *child;
	hq_integration_result_t result;
	char topic[NODERED_TOPIC_MAX_LEN];
	char *printed = NULL;
	cJSON *data = NULL;
	uint32_t seq = 0u;
	uint32_t seq_field;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	/* The lookup, the event sequence counter, the publication and the
	 * pending event documents are one pump operation: a removal cannot free
	 * the slot while the event is being numbered and published, and the
	 * retry timer cannot publish a document beside the update of the child. */
	pump_lock();
	child = find_child(device_id);
	if (child == NULL) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	(void)flush_pending_announcements_locked();
	if (!identifier_is_valid(entity, HQ_INTEGRATION_ENTITY_ID_MAX_LEN) ||
	    !identifier_is_valid(name, NODERED_EVENT_NAME_MAX_LEN)) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}
	if (!build_child_topic(child->id, "event", topic, sizeof(topic))) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	result = parse_event_data(data_json, &data);
	if (result != HQ_INTEGRATION_OK) {
		pump_unlock();
		return result;
	}
	if (!integration_is_connected() || !mqtt_app_is_connected()) {
		cJSON_Delete(data);
		pump_unlock();
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}
	/* The events the child still holds were numbered from its last accepted
	 * one, consecutively: the new event takes the number after them, so no
	 * two of them are numbered alike. */
	seq_field = child->event_seq + (uint32_t)child->pending_event_count;
	result = build_event_document(entity, name, data, &seq_field, &seq,
				      &printed);
	if (result != HQ_INTEGRATION_OK) {
		pump_unlock();
		return result;
	}

	/* An event the transport refused is still pending: the new one never
	 * overtakes it, it waits behind it in the child. */
	if (child->pending_event_count == 0u &&
	    mqtt_app_publish(topic, printed, NODERED_EVENT_QOS, false)) {
		cJSON_free(printed);
		child->event_seq = seq;
		pump_unlock();
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}

	/* The bounded transport queue refused the document: the child keeps it
	 * whole - with its `seq` and `event_id` - and the pending pump (the next
	 * API call and the deferred retry timer) hands it over. */
	if (!queue_child_event(child, printed, seq)) {
		cJSON_free(printed);
		osal_log_warning("[nodered] child event queue is full");
	}
	set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
	pump_unlock();
	return HQ_INTEGRATION_ERR_TRANSPORT;
}

hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	(void)flush_pending_announcements();
	/* Registration and unregistration of the handler are one pump
	 * transaction with the dispatch path: a command that passed the NULL
	 * check under the lock cannot call a handler cleared in between. */
	pump_lock();
	if (handler == NULL) {
		state_lock();
		s_integration.child_handler = NULL;
		s_integration.child_user_data = NULL;
		state_unlock();
		drop_children_command_subscriptions();
		if (s_integration.command_handler == NULL) {
			drop_command_subscription();
		}
		pump_unlock();
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}

	state_lock();
	s_integration.child_handler = handler;
	s_integration.child_user_data = user_data;
	state_unlock();
	/* The device's own filter comes along: without a command handler its
	 * commands are still answered. */
	bool subscribed = ensure_command_subscription();

	if (!ensure_children_command_subscriptions() || !subscribed) {
		pump_unlock();
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}
	pump_unlock();

	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

static uint32_t refused(const char *filter)
{
	return mqtt_app_subscription_state(filter) ==
			       MQTT_SUBSCRIPTION_REFUSED ?
		       1u :
		       0u;
}

/**
 * Subscriptions of this integration the broker refuses. Takes no pump lock, so
 * the status stays readable from any callback.
 */
static uint32_t count_refused_subscriptions(void)
{
	char filter[NODERED_TOPIC_MAX_LEN];
	uint32_t count = 0u;

	if (s_integration.command_subscribed) {
		count += refused(s_integration.command_filter);
	}
	if (s_integration.heartbeat_subscribed) {
		count += refused(s_integration.heartbeat_topic);
	}
	for (size_t index = 0; index < HQ_INTEGRATION_CHILDREN_MAX; index++) {
		const nodered_child_t *child = &s_integration.children[index];
		bool subscribed;

		/* The id does not change while the flag is set. */
		state_lock();
		subscribed = child->command_subscribed &&
			     build_child_topic(child->id, "cmd/+", filter,
					       sizeof(filter));
		state_unlock();
		if (subscribed) {
			count += refused(filter);
		}
	}
	return count;
}

hq_integration_result_t
hq_integration_status(hq_integration_status_t *out_status)
{
	if (out_status == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	out_status->connection = HQ_INTEGRATION_CONNECTION_OFFLINE;
	out_status->initialized = false;
	out_status->command_handler_set = false;
	out_status->last_error = 0;
	out_status->published_states = 0u;
	out_status->received_commands = 0u;
	out_status->refused_subscriptions = 0u;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_OK;
	}

	/* READY is the state a consumer waits for before it sends a command: the
	 * session is up and the device has said what it is (`meta`). */
	state_lock();
	out_status->connection = (s_integration.meta_published &&
				  s_integration.connected) ?
					 HQ_INTEGRATION_CONNECTION_READY :
					 HQ_INTEGRATION_CONNECTION_CONNECTING;
	out_status->initialized = true;
	out_status->command_handler_set =
		s_integration.command_handler != NULL;
	out_status->last_error = s_integration.last_error;
	out_status->published_states = s_integration.published_states;
	out_status->received_commands = s_integration.received_commands;
	state_unlock();
	out_status->refused_subscriptions = count_refused_subscriptions();

	return HQ_INTEGRATION_OK;
}
