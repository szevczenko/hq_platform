#ifndef HQ_ENTITY_MQTT_H
#define HQ_ENTITY_MQTT_H

#include <stdbool.h>
#include <stdint.h>

#include "hq_entity.h"
#include "hq_integration.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE 8u
#define HQ_ENTITY_MQTT_COMMAND_PAYLOAD_MAX_BYTES 1536u
#define HQ_ENTITY_MQTT_EVENT_QUEUE_SIZE 8u
#define HQ_ENTITY_MQTT_EVENT_DATA_MAX_BYTES 512u
#define HQ_ENTITY_MQTT_HEARTBEAT_QUEUE_SIZE 2u

/** Observer called from hq_entity_mqtt_step() for each new heartbeat sequence. */
typedef void (*hq_entity_mqtt_heartbeat_observer_fn_t)(uint32_t seq, void *user);

/**
 * Set or clear the stepping-context heartbeat observer.  The adapter owns the
 * transport registration; the observer runs after a new sequence has marked
 * the device game-active, never in the transport callback.  Call after
 * hq_entity_mqtt_start().
 */
hq_integration_result_t hq_entity_mqtt_set_heartbeat_observer(
	hq_entity_t *dev, hq_entity_mqtt_heartbeat_observer_fn_t observer, void *user);

struct cJSON;

/**
 * Adds application members to the state document object @p state. Return false
 * to fail the publication.
 */
typedef bool (*hq_entity_mqtt_state_members_fn_t)(struct cJSON *state, void *user);

/**
 * Set or clear the source of application members of the state document. It
 * runs in hq_entity_mqtt_step(). Call after hq_entity_mqtt_start().
 */
hq_integration_result_t hq_entity_mqtt_set_state_members(
	hq_entity_t *dev, hq_entity_mqtt_state_members_fn_t members, void *user);

/**
 * Start the process-wide MQTT adapter for one initialized entity device.
 *
 * The selected integration must already be initialized. This registers the
 * command and controller-heartbeat callbacks and the entity event callback.
 * Only one device can be attached at a time. If either integration
 * registration fails, all registrations made by this call are rolled back.
 */
hq_integration_result_t hq_entity_mqtt_start(hq_entity_t *dev);

/**
 * Run one adapter iteration in the entity device's stepping task.
 *
 * Heartbeats are applied first, then queued commands are decoded and
 * dispatched, their results published, queued events forwarded, and the whole
 * state document published if it differs from the last successful publication.
 * The state object has one member per entity, a boolean "failsafe" member and
 * an optional "params" object keyed by <entity>.<parameter> (or by the plain
 * identifier for device parameters).
 *
 * A new heartbeat sequence marks the game active and refreshes the timeout.
 * While active, CONFIG_HQ_ENTITY_MQTT_HEARTBEAT_TIMEOUT_MS expires into the
 * entity fail-safe state; zero disables that timeout. now_ms is the monotonic
 * millisecond clock used for this timeout and is wrap-safe.
 *
 * The first error is returned after all pending work has been attempted.
 * Accepted command callbacks only enqueue work. A command that cannot fit the
 * bounded queue or its public payload bound is rejected as backpressure;
 * every accepted command is dispatched and answered here, never in its
 * transport callback.
 */
hq_integration_result_t hq_entity_mqtt_step(hq_entity_t *dev, uint32_t now_ms);

/** Unregister all callbacks and release the process-wide adapter. */
void hq_entity_mqtt_stop(hq_entity_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_MQTT_H */
