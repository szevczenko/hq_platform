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
 *                      `command_result_payload`,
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
 * The two device-wide members of the envelope that the adapter cannot know are
 * lifted out of the caller's document when it carries them: a boolean
 * `failsafe` and an object `params` (both reserved names). Every other member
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
 * `<boot id>-<seq>`, where the boot id identifies this start of the device, so
 * a consumer can de-duplicate a redelivery and still tell apart an event of
 * the previous boot. The counter does not wrap: the event numbered
 * UINT32_MAX is the last one of a boot and the next publication is refused.
 *
 * Health
 * ------
 * The `health` document (QoS 0, not retained) is published every
 * CONFIG_HQ_NODERED_HEALTH_PERIOD_S seconds (0 switches it off) by an OSAL
 * timer: uptime, the number of reconnects of the session and, when the
 * platform reports it (osal_task_get_free_heap_bytes()), the free heap.
 *
 * The two documents are built whole or not at all: a member that cannot be
 * allocated fails the publication instead of putting a document the schema
 * refuses on the wire, and a refused event does not spend its sequence number.
 *
 * The health timer runs on its own thread. The session state it reports on
 * (connection, reconnect count, wall clock, last error) is guarded by a state
 * lock; the timer takes a snapshot under it and builds and publishes the
 * document outside it. Its shutdown is synchronous on every OSAL: a
 * publication that is still running when deinit begins is waited out, and a
 * callback the OSAL timer task delivers after the delete was only queued (the
 * ESP-IDF osal_timer_delete() does) is turned away from the session before it
 * touches it.
 *
 * Child devices belong to the following work package of this component: the
 * calls that need them answer #HQ_INTEGRATION_ERR_UNSUPPORTED.
 *
 * The transport is plaintext `mqtt://`: TLS and per-device certificates are
 * outside the POC (docs/ESCAPE_ROOM_POC.md §1.3), so a TLS endpoint is rejected
 * instead of being negotiated without verification.
 *******************************************************************************
 */

#include "hq_integration.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "hq_config.h"
#include "mqtt_app.h"
#include "mqtt_config.h"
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
	 * Identity of this boot of the device: the uptime in milliseconds at
	 * hq_integration_init(). It is the first half of the `event_id` of every
	 * event, so an event of the previous boot is not de-duplicated as this
	 * one (er_gateway.c keeps the same rule).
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
	/** Topic of the game-controller heartbeat, empty without room_id. */
	char heartbeat_topic[NODERED_TOPIC_MAX_LEN];
	/** Was the persistent heartbeat subscription registered? */
	bool heartbeat_subscribed;
	hq_integration_heartbeat_fn_t heartbeat_handler;
	void *heartbeat_user_data;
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
 * Lock of the session state the health timer shares with the thread that
 * drives the integration (the MQTT poll context): the connection state, the
 * reconnect count, the wall clock and the last error. It is taken for the
 * snapshot a document is built from and never held across a transport call,
 * so a slow publication on one thread cannot block the other.
 *
 * Created by the first hq_integration_init() and kept for the lifetime of the
 * component: it is never deleted, because a health callback can be preempted
 * between the s_state_lock_created check of state_lock() and
 * osal_mutex_take(), and a shutdown that ran to completion in between must
 * not free the handle the resumed callback takes. Until the first init() the
 * helpers are no-ops, which is what the calls made before it and in the unit
 * tests rely on.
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

/** Note the result of the last call of the integration (locked: the health
 *  timer reports its own failures on its own thread). */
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
	/** The handler answered UNHANDLED: no result was published. */
	NODERED_COMMAND_OUTCOME_SILENT = 0,
	NODERED_COMMAND_OUTCOME_OK,
	NODERED_COMMAND_OUTCOME_REJECTED,
	/** The answer of the handler is not a JSON document. */
	NODERED_COMMAND_OUTCOME_ERROR,
	/** The command arrived after its `expires_at`. */
	NODERED_COMMAND_OUTCOME_EXPIRED
} nodered_command_outcome_t;

typedef struct nodered_command_record {
	bool used;
	nodered_command_outcome_t outcome;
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

/**
 * Monotonic clock behind the uptime of the device and its wall clock. A test
 * replaces it with nodered_integration_set_uptime_source(); it lives outside
 * s_integration so it is not cleared with the state of a session.
 */
static uint32_t (*s_uptime_source)(void) = osal_task_get_time_ms;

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

/** The OSAL timer of the health document, when one was created. */
static osal_timer_id_t s_health_timer;
static bool s_health_timer_created;
/**
 * The timer of the session whose health publications are admitted: the OSAL
 * hands a callback the handle of the timer that expired it, and only the
 * handle of the timer start_health_timer() armed last is. stop_health_timer()
 * clears it first, so a callback the timer task delivers around the shutdown
 * (the ESP-IDF osal_timer_delete() only queues xTimerDelete() and returns, so
 * a running or a still pending callback is not joined by the delete) carries
 * the handle of a timer that is no longer armed and stays away from the
 * session it is tearing down - also across a re-init, which arms a new timer
 * with a new handle instead of clearing a guard the old callback shares. Read
 * and written under the state lock.
 */
static osal_timer_id_t s_armed_health_timer;
/**
 * Health publications that have started and have not returned yet, counted by
 * the callbacks the armed timer admitted. Every access - the increment and
 * the decrement of the callback, and the poll of the shutdown that waits the
 * publications out - is one critical section under the state lock, so the
 * shutdown observes the count of exactly those publications that were
 * admitted before it disarmed the timer.
 */
static uint32_t s_health_callbacks_active;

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
static void publish_availability(const char *message)
{
	bool connected;

	state_lock();
	connected = s_integration.connected;
	state_unlock();

	if (!connected || s_integration.availability_topic[0] == '\0') {
		return;
	}

	if (!mqtt_app_publish(s_integration.availability_topic, message,
			      NODERED_PUBLISH_QOS, true)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
	}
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
 * Build the `meta` document of this firmware variant.
 *
 * `meta` describes the device contract, not its run time, so it carries no
 * timestamp and is the same document on every connect.
 *
 * @param[out] out_payload Heap string of the document; the caller releases it
 *                         with cJSON_free().
 *
 * @return true when the document was built.
 */
static bool build_meta_payload(char **out_payload)
{
	cJSON *root;
	cJSON *entities;
	char *printed;

	root = cJSON_CreateObject();
	if (root == NULL) {
		return false;
	}

	(void)cJSON_AddNumberToObject(root, "v", 1);
	(void)cJSON_AddStringToObject(root, "device_type",
				      s_integration.device_type);
	(void)cJSON_AddStringToObject(root, "contract_rev",
				      s_integration.contract_rev);
	(void)cJSON_AddStringToObject(root, "fw_version",
				      s_integration.fw_version);
	(void)cJSON_AddStringToObject(root, "name", s_integration.device_name);

	entities = s_integration.meta_entities_json[0] != '\0' ?
			   cJSON_ParseWithOpts(s_integration.meta_entities_json,
					       NULL, true) :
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

/**
 * Wrap the entity states @p state_json into the state_payload envelope.
 *
 * The caller's document is the `entities` object of the envelope; a boolean
 * `failsafe` and an object `params` member of it are the device-wide members
 * of the envelope and are lifted out (see the file header).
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
	cJSON_Delete(envelope);
	cJSON_Delete(entities);
	cJSON_free(printed);
	return result;
}

/* ------------------------------------------------------------------------- */
/* Events and health                                                         */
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
 * The session state a `health` document is built from, taken under the state
 * lock: the health timer runs on its own thread, so it never reads a state the
 * poll thread is halfway through updating.
 */
typedef struct nodered_health_snapshot {
	bool initialized;
	bool connected;
	uint32_t connects;
	/** Wall clock of the document, taken with the rest of the snapshot. */
	nodered_clock_snapshot_t clock;
	/** Topic of the document; written by init() before the timer exists. */
	char topic[NODERED_TOPIC_MAX_LEN];
} nodered_health_snapshot_t;

/** Take the snapshot of the session the health document describes. */
static void take_health_snapshot(nodered_health_snapshot_t *out)
{
	state_lock();
	out->initialized = s_integration.initialized;
	out->connected = s_integration.connected;
	out->connects = s_integration.connects;
	out->clock.now_ms = uptime_ms();
	out->clock.valid = s_integration.clock_valid;
	out->clock.ts_ms = s_integration.clock_ts_ms;
	out->clock.heartbeat_uptime_ms = s_integration.clock_uptime_ms;
	memcpy(out->topic, s_integration.health_topic, sizeof(out->topic));
	state_unlock();
}

/**
 * Build the `health` document of a session snapshot.
 *
 * The uptime and the `ts` of the document come from the clock of the snapshot;
 * `reconnects` is the number of times the broker session was re-established
 * since init() and `has_free_heap` / `free_bytes` the free heap of the
 * platform, which is left out when the platform reports none
 * (osal_task_get_free_heap_bytes(): the host build has no heap of its own).
 *
 * Every member of the document is required by the health_payload schema, so a
 * document that lost one to an allocation failure is refused here instead of
 * being published as a valid one.
 *
 * @param[out] out_payload Heap string of the document; the caller releases it
 *                         with cJSON_free().
 *
 * @return true when the document was built.
 */
static bool build_health_payload(const nodered_health_snapshot_t *snapshot,
				 bool has_free_heap, uint32_t free_bytes,
				 char **out_payload)
{
	cJSON *root;
	char *printed;
	uint32_t reconnects;
	uint32_t now_ms;
	double ts_ms;

	root = cJSON_CreateObject();
	if (root == NULL) {
		return false;
	}

	reconnects = snapshot->connects > 0u ? snapshot->connects - 1u : 0u;
	now_ms = snapshot->clock.now_ms;
	ts_ms = (double)snapshot_clock_ms(&snapshot->clock);

	if (cJSON_AddNumberToObject(root, "v", 1) == NULL ||
	    cJSON_AddNumberToObject(root, "ts", ts_ms) == NULL ||
	    cJSON_AddNumberToObject(root, "uptime_ms", (double)now_ms) ==
		    NULL ||
	    cJSON_AddNumberToObject(root, "reconnects", (double)reconnects) ==
		    NULL ||
	    (has_free_heap &&
	     cJSON_AddNumberToObject(root, "free_heap_bytes",
				     (double)free_bytes) == NULL)) {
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
	uint32_t free_bytes = 0;
	bool has_free_heap;

	/* The lock is held for the snapshot only: the document is built and
	 * published outside it, so the health timer never blocks the poll thread
	 * for the length of a publication. */
	take_health_snapshot(&snapshot);

	if (!snapshot.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (!snapshot.connected || !mqtt_app_is_connected()) {
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		return HQ_INTEGRATION_ERR_NOT_CONNECTED;
	}

	has_free_heap = s_free_heap_source != NULL &&
			s_free_heap_source(&free_bytes);
	if (!build_health_payload(&snapshot, has_free_heap, free_bytes,
				  &payload)) {
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
		return HQ_INTEGRATION_ERR_NO_RESOURCE;
	}

	if (!mqtt_app_publish(snapshot.topic, payload, NODERED_HEALTH_QOS,
			      false)) {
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
	bool admitted;

	/* The check and the count are one critical section, so exactly one of
	 * the two holds: either the shutdown sees this publication in flight
	 * and waits it out, or this callback sees its generation disarmed and
	 * stays away from the session it is tearing down. A callback the timer
	 * task delivers around a shutdown carries the handle of the timer that
	 * expired it, which is the armed one only while that timer's session
	 * runs; the handle of a deleted timer - or of a timer a re-init armed
	 * after it - is not. */
	state_lock();
	admitted = timer_id == s_armed_health_timer;
	if (admitted) {
		s_health_callbacks_active++;
	}
	state_unlock();

	if (!admitted) {
		return;
	}

	(void)nodered_integration_publish_health();

	state_lock();
	s_health_callbacks_active--;
	state_unlock();
}

/**
 * Start the periodic health publication when the configured period is not 0.
 *
 * The publication is diagnostics, not part of a session: a platform that
 * cannot give the bridge a timer (the timer table is full) logs it and keeps
 * the session from init() running instead of failing the integration.
 */
static void start_health_timer(void)
{
	/* A session without a period publishes no periodic health document;
	 * nothing is armed, so a callback left over from the previous timer is
	 * turned away by the handle check just the same. */
	if (s_health_period_s == 0u) {
		return;
	}

	if (osal_timer_create(&s_health_timer, "nodered_health",
			      s_health_period_s * 1000u, true,
			      health_timer_callback, NULL, NULL,
			      0u) != OSAL_SUCCESS) {
		osal_log_warning("[nodered] health timer not created");
		return;
	}

	/* The timer is armed before it is started, so the callback of its first
	 * expiry is admitted. A re-init arms a fresh timer with a fresh handle:
	 * a callback still pending from the timer the previous session deleted
	 * carries the old handle, which is not the armed one. */
	state_lock();
	s_armed_health_timer = s_health_timer;
	state_unlock();

	if (osal_timer_start(s_health_timer, 0u) != OSAL_SUCCESS) {
		state_lock();
		s_armed_health_timer = NULL;
		state_unlock();
		osal_log_warning("[nodered] health timer not started");
		(void)osal_timer_delete(s_health_timer, 0u);
		return;
	}

	s_health_timer_created = true;
}

/**
 * Stop the health timer and wait out a publication it is still running.
 *
 * The timer is disarmed first: from that moment no callback is admitted any
 * more, whichever timer it comes from, so a publication the shutdown waits
 * out below is one that was already in flight. The shutdown itself is not
 * synchronous on every OSAL: osal_timer_delete() does not join a running or a
 * still pending callback everywhere (the ESP-IDF one queues xTimerDelete()
 * and returns), so the stop and the delete are commanded with
 * OSAL_MAX_DELAY (a full command queue must not lose the shutdown of the
 * timer) and their results are checked, and a publication that had already
 * started is waited out: until it has returned, the session state it reads
 * must stay alive.
 */
static void stop_health_timer(void)
{
	uint32_t active;

	if (!s_health_timer_created) {
		return;
	}

	/* Disarm before the timer is touched: a callback the timer task
	 * delivers from here on - including one still pending when the delete
	 * below is queued - carries the handle of the disarmed timer and is
	 * turned away. */
	state_lock();
	s_armed_health_timer = NULL;
	state_unlock();

	if (osal_timer_stop(s_health_timer, OSAL_MAX_DELAY) != OSAL_SUCCESS) {
		osal_log_warning("[nodered] health timer not stopped");
	}
	if (osal_timer_delete(s_health_timer, OSAL_MAX_DELAY) != OSAL_SUCCESS) {
		osal_log_warning("[nodered] health timer not deleted");
	}
	s_health_timer_created = false;

	/* A publication that was admitted before the disarm is waited out under
	 * the same lock it is counted under, so the loop reads the count of a
	 * moment instead of racing the decrement of a callback that is still
	 * publishing. */
	do {
		state_lock();
		active = s_health_callbacks_active;
		state_unlock();
		if (active > 0u) {
			(void)osal_task_delay_ms(1u);
		}
	} while (active > 0u);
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
 * Replace the sequence number of the last event published: the next event of
 * the session is numbered from here.
 *
 * Only tests use it: reaching the end of the 32-bit counter takes four billion
 * events, so the refusal of a publication at UINT32_MAX is verified from a
 * counter set next to it.
 */
void nodered_integration_set_event_seq(uint32_t seq)
{
	s_integration.event_seq = seq;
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
static void publish_command_result(const char *name, const char *corr_id,
				   bool ok, const char *code, const char *error,
				   cJSON *response)
{
	char topic[NODERED_TOPIC_MAX_LEN];
	cJSON *result;
	const char *effective_code = code;
	const char *effective_error = error;
	char *printed;
	int written;

	written = snprintf(topic, sizeof(topic), "hq/v1/%s/%s/cmd/%s/res",
			   s_integration.site_id,
			   s_integration.integration_id, name);
	if (written < 0 || (size_t)written >= sizeof(topic)) {
		set_last_error(HQ_INTEGRATION_ERR_INVALID_ARGUMENT);
		cJSON_Delete(response);
		osal_log_warning("[nodered] command result topic too long");
		return;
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
		return;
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
		return;
	}

	if (!mqtt_app_publish(topic, printed, NODERED_COMMAND_QOS, false)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		osal_log_warning(
			"[nodered] command result publication failed (len=%u)",
			(unsigned)strlen(printed));
	}
	cJSON_free(printed);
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
	case NODERED_COMMAND_OUTCOME_SILENT:
	default:
		*ok_out = false;
		*code_out = "";
		*error_out = NULL;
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
 *         answered. #NODERED_COMMAND_OUTCOME_SILENT publishes nothing.
 */
static nodered_command_outcome_t
publish_command_outcome(const char *name, const char *corr_id,
			nodered_command_outcome_t outcome,
			const char *response_text)
{
	cJSON *response = NULL;
	bool ok;
	const char *code;
	const char *error;

	if (outcome == NODERED_COMMAND_OUTCOME_SILENT) {
		return outcome;
	}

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
	publish_command_result(name, corr_id, ok, code, error, response);

	return outcome;
}

/**
 * Find @p command_id in the window of the most recent commands.
 *
 * @return The record of the command, or NULL when the id is not in the window.
 */
static const nodered_command_record_t *
command_window_find(const char *command_id)
{
	for (size_t index = 0; index < NODERED_COMMAND_WINDOW; index++) {
		const nodered_command_record_t *record =
			&s_command_window[index];

		if (record->used &&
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
static void command_window_store(const char *command_id,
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

static void nodered_integration_on_message(const char *topic,
					   const char *message,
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
	const char *name = NULL;
	const char *error;
	const nodered_command_record_t *record;
	cJSON *root = NULL;
	char *params_printed = NULL;
	size_t name_length;

	if (!match_command_topic(topic, &name)) {
		return;
	}
	name_length = strlen(name);
	if (name_length == 0u ||
	    name_length > HQ_INTEGRATION_COMMAND_NAME_MAX_LEN) {
		osal_log_warning("[nodered] command name rejected (len=%u)",
				 (unsigned)name_length);
		return;
	}

	s_command_corr_id[0] = '\0';
	/* See the heartbeat callback: an embedded NUL would make the JSON parser
	 * validate the prefix of the payload and drop the rest. */
	if (message != NULL && memchr(message, '\0', message_len) != NULL) {
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "malformed command envelope",
				       NULL);
		return;
	}
	if (!copy_command_payload(message, message_len, s_command_payload,
				  sizeof(s_command_payload))) {
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "command payload too large",
				       NULL);
		return;
	}

	root = cJSON_ParseWithOpts(s_command_payload, NULL, true);
	if (root == NULL || !cJSON_IsObject(root)) {
		cJSON_Delete(root);
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "malformed command envelope",
				       NULL);
		return;
	}
	if (!extract_corr_id(root, s_command_corr_id,
			    sizeof(s_command_corr_id))) {
		cJSON_Delete(root);
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", "corr_id too long", NULL);
		return;
	}

	error = validate_command_envelope(root, &params, &command_id,
					  &expires_at);
	if (error != NULL) {
		cJSON_Delete(root);
		publish_command_result(name, s_command_corr_id, false,
				       "malformed", error, NULL);
		return;
	}

	/* A command the window still holds is answered from the stored result
	 * and never reaches the handler again: QoS 1 delivers a command twice.
	 * The duplicate is checked before the expiry, so a redelivery of a
	 * command that has run is answered with what the device did. */
	record = command_window_find(command_id);
	if (record != NULL) {
		(void)publish_command_outcome(name, s_command_corr_id,
					      record->outcome,
					      record->response);
		cJSON_Delete(root);
		return;
	}

	if (command_is_expired(expires_at)) {
		osal_log_warning("[nodered] command %s arrived after its "
				 "expires_at",
				 command_id);
		outcome = publish_command_outcome(
			name, s_command_corr_id,
			NODERED_COMMAND_OUTCOME_EXPIRED, NULL);
		command_window_store(command_id, outcome, NULL);
		cJSON_Delete(root);
		return;
	}

	if (params != NULL) {
		params_printed = cJSON_PrintUnformatted(params);
		if (params_printed == NULL) {
			cJSON_Delete(root);
			publish_command_result(name, s_command_corr_id, false,
					       "malformed",
					       "command params unavailable",
					       NULL);
			return;
		}
		params_json = params_printed;
	}

	if (s_integration.command_handler == NULL) {
		cJSON_free(params_printed);
		cJSON_Delete(root);
		return;
	}

	memset(&command, 0, sizeof(command));
	command.name = name;
	command.payload_json = params_json;
	command.request_id = 0;
	memset(response, 0, sizeof(response));

	s_integration.received_commands++;
	result = s_integration.command_handler(
		&command, response, sizeof(response),
		s_integration.command_user_data);

	outcome = NODERED_COMMAND_OUTCOME_SILENT;
	if (result == HQ_INTEGRATION_COMMAND_ACCEPTED ||
	    result == HQ_INTEGRATION_COMMAND_REJECTED) {
		outcome = result == HQ_INTEGRATION_COMMAND_ACCEPTED ?
				  NODERED_COMMAND_OUTCOME_OK :
				  NODERED_COMMAND_OUTCOME_REJECTED;
		response_text = response;
	}

	outcome = publish_command_outcome(name, s_command_corr_id, outcome,
					  response_text);
	command_window_store(command_id, outcome, response_text);

	cJSON_free(params_printed);
	cJSON_Delete(root);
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
	if (s_integration.heartbeat_handler != NULL) {
		s_integration.heartbeat_handler(
			ts_ms, seq, s_integration.heartbeat_user_data);
	}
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

/* ------------------------------------------------------------------------- */
/* Transport callbacks                                                       */
/* ------------------------------------------------------------------------- */

/**
 * Every (re)connect announces the device: `meta` first (a consumer learns what
 * the device is before anything it says changes), then `availability` = online,
 * then the last state document, so a consumer that was not listening during the
 * session rebuilds its view from the retained messages
 * (docs/ESCAPE_ROOM_POC.md §5.1).
 */
static void nodered_integration_on_connect(void)
{
	char *meta = NULL;

	/* The session the health timer reports on starts here: the timer thread
	 * reads this state under the same lock. */
	state_lock();
	s_integration.connected = true;
	s_integration.meta_published = false;
	s_integration.last_error = 0;
	s_integration.connects++;
	state_unlock();

	osal_log_info("[nodered] connected to %s", s_integration.endpoint);

	if (build_meta_payload(&meta)) {
		if (publish_retained(s_integration.meta_topic, meta)) {
			state_lock();
			s_integration.meta_published = true;
			state_unlock();
		}
		cJSON_free(meta);
	} else {
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
	}

	publish_availability(NODERED_AVAILABILITY_ONLINE);

	if (s_integration.last_state[0] != '\0') {
		(void)publish_retained(s_integration.state_topic,
				       s_integration.last_state);
	}

	/* A persistent subscription is replayed by the transport on every
	 * connect; this retries a registration that failed while the handler was
	 * already registered. */
	if (s_integration.command_handler != NULL &&
	    !s_integration.command_subscribed) {
		(void)ensure_command_subscription();
	}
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

	/* The lock the health timer shares the session state through: it exists
	 * before the timer and before the transport can report a connection. */
	if (!s_state_lock_created) {
		if (osal_mutex_create(&s_state_lock, "nodered_state") !=
		    OSAL_SUCCESS) {
			osal_log_error("[nodered] state lock not created");
			return HQ_INTEGRATION_ERR_NO_RESOURCE;
		}
		s_state_lock_created = true;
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
	state_lock();
	s_integration.initialized = true;
	s_integration.last_error = 0;
	/* The boot id of this session: it is the half of the `event_id` that
	 * tells this start of the device from the previous one. */
	s_integration.boot_id = uptime_ms();
	state_unlock();
	/* The transport may report the connection from mqtt_app_init() itself
	 * (the connect callback), so the lock is not held across it. */
	mqtt_app_init();
	s_integration.mqtt_started = true;
	state_lock();
	s_integration.connected = mqtt_app_is_connected();
	state_unlock();
	start_health_timer();

	osal_log_info("[nodered] initialized (id=%s, site=%s, endpoint=%s)",
		      s_integration.integration_id, s_integration.site_id,
		      s_integration.endpoint);
	return HQ_INTEGRATION_OK;
}

void hq_integration_deinit(void)
{
	bool connected = false;

	/* The timer publishes on its own thread: it goes first, and its shutdown
	 * is synchronous (see stop_health_timer()), so no publication of it is
	 * running when the session it reports on ends. */
	stop_health_timer();

	if (s_integration.initialized && s_integration.mqtt_started) {
		/* The clean half of the availability contract: the DISCONNECT the
		 * transport sends suppresses the will, so the shutdown reports
		 * `offline` itself. */
		publish_availability(NODERED_AVAILABILITY_OFFLINE);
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
		drop_command_subscription();
		drop_heartbeat_subscription();
		/* The will is consumer-owned state that survives mqtt_app_deinit(),
		 * so it is cleared here: a later session must not inherit this
		 * availability topic, which would report a foreign device offline. */
		(void)mqtt_app_set_will(NULL);
		mqtt_app_deinit();
	}

	/* No other thread reads the state the lock protected anymore - the
	 * health timer is gone and the transport is stopped: it goes with the
	 * session. The lock itself stays: a health callback that was preempted
	 * on its way into state_lock() may still take it after this deinit
	 * returned, so the handle must remain valid (see the note at
	 * s_state_lock). */
	state_lock();
	reset_state();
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

	built = build_state_payload(state_json, s_integration.last_state,
				    sizeof(s_integration.last_state));
	if (built != HQ_INTEGRATION_OK) {
		set_last_error(built);
		return built;
	}

	/* The document is the state of the device even when the publication
	 * failed: the reconnect that follows sends it again. */
	if (!publish_retained(s_integration.state_topic,
			      s_integration.last_state)) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	s_integration.published_states++;
	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (handler == NULL) {
		s_integration.command_handler = NULL;
		s_integration.command_user_data = NULL;
		drop_command_subscription();
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}

	s_integration.command_handler = handler;
	s_integration.command_user_data = user_data;
	if (!ensure_command_subscription()) {
		/* The handler stays registered; the next connection event retries
		 * the subscription. */
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json)
{
	cJSON *root = NULL;
	cJSON *data = NULL;
	char event_id[NODERED_EVENT_ID_MAX_LEN];
	char *printed = NULL;
	uint32_t seq;
	bool connected;
	hq_integration_result_t result = HQ_INTEGRATION_ERR_INVALID_ARGUMENT;

	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (!identifier_is_valid(entity, HQ_INTEGRATION_ENTITY_ID_MAX_LEN) ||
	    !identifier_is_valid(name, NODERED_EVENT_NAME_MAX_LEN)) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	if (!is_blank(data_json)) {
		data = cJSON_ParseWithOpts(data_json, NULL, true);
		if (data == NULL || !cJSON_IsObject(data)) {
			cJSON_Delete(data);
			return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
		}
	}

	/* A snapshot of the connection, not a read beside it: the transport
	 * reports it from its own thread. */
	state_lock();
	connected = s_integration.connected;
	state_unlock();
	if (!connected || !mqtt_app_is_connected()) {
		set_last_error(HQ_INTEGRATION_ERR_NOT_CONNECTED);
		result = HQ_INTEGRATION_ERR_NOT_CONNECTED;
		goto done;
	}

	/* The sequence number of the next event: it advances only once the event
	 * is on the wire, so a publication that failed is retried with the same
	 * `seq` and `event_id` instead of a gap. It never wraps back to 1: a
	 * consumer that de-duplicates on `event_id` would take the event of a
	 * wrapped counter for the first event of this boot. */
	if (s_integration.event_seq == UINT32_MAX) {
		osal_log_error("[nodered] event sequence number exhausted");
		set_last_error(HQ_INTEGRATION_ERR_NO_RESOURCE);
		result = HQ_INTEGRATION_ERR_NO_RESOURCE;
		goto done;
	}
	seq = s_integration.event_seq + 1u;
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

	if (!mqtt_app_publish(s_integration.event_topic, printed,
			      NODERED_EVENT_QOS, false)) {
		set_last_error(HQ_INTEGRATION_ERR_TRANSPORT);
		result = HQ_INTEGRATION_ERR_TRANSPORT;
		goto done;
	}

	s_integration.event_seq = seq;
	set_last_error(0);
	result = HQ_INTEGRATION_OK;

done:
	cJSON_Delete(data);
	cJSON_Delete(root);
	if (printed != NULL) {
		cJSON_free(printed);
	}
	return result;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	if (!s_integration.initialized) {
		return HQ_INTEGRATION_ERR_NOT_INITIALIZED;
	}

	if (handler == NULL) {
		s_integration.heartbeat_handler = NULL;
		s_integration.heartbeat_user_data = NULL;
		set_last_error(0);
		return HQ_INTEGRATION_OK;
	}

	s_integration.heartbeat_handler = handler;
	s_integration.heartbeat_user_data = user_data;
	if (s_integration.room_id[0] != '\0' &&
	    !ensure_heartbeat_subscription()) {
		return HQ_INTEGRATION_ERR_TRANSPORT;
	}

	set_last_error(0);
	return HQ_INTEGRATION_OK;
}

hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child)
{
	(void)child;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	(void)device_id;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_set_child_online(const char *device_id,
							bool online)
{
	(void)device_id;
	(void)online;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id,
				   const char *state_json)
{
	(void)device_id;
	(void)state_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json)
{
	(void)device_id;
	(void)entity;
	(void)name;
	(void)data_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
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

	return HQ_INTEGRATION_OK;
}
