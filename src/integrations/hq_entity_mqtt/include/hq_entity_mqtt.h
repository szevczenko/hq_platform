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
 * transport registration; the observer runs in hq_entity_mqtt_step(), never
 * in the transport callback.  Supervising the heartbeat is the application's
 * job: the adapter has no timeout and a heartbeat changes nothing in the
 * entity device.  Call after hq_entity_mqtt_start().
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
 * The game becomes active only through the "game" command. now_ms is not
 * used by the adapter.
 *
 * The first error is returned after all pending work has been attempted.
 * Accepted command callbacks only enqueue work. A command is rejected with
 * code "busy" when the bounded queue is full and "malformed" when its name or
 * payload exceeds the public bound; every accepted command is dispatched and
 * answered here, never in its transport callback. A result the integration
 * cannot send is kept and published by a later step; the command is not
 * executed again. It keeps its place in the queue until then, so at most
 * HQ_ENTITY_MQTT_COMMAND_QUEUE_SIZE commands wait, for execution or for
 * their result to be sent.
 */
hq_integration_result_t hq_entity_mqtt_step(hq_entity_t *dev, uint32_t now_ms);

/** Unregister all callbacks and release the process-wide adapter. */
void hq_entity_mqtt_stop(hq_entity_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_MQTT_H */
