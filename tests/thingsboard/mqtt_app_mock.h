/**
 *******************************************************************************
 * @file    mqtt_app_mock.h
 * @brief   Mock of mqtt_app for ThingsBoard unit tests
 *******************************************************************************
 */

#ifndef MQTT_APP_MOCK_H
#define MQTT_APP_MOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_config.h"
#include "mqtt_app.h"

/* Track mock state for assertions */
#define MOCK_MAX_PUBLISHES 32
#define MOCK_MAX_TOPIC_LEN 256
/* Same bound as the MQTT client (MQTT_APP_MESSAGE_MAX_LEN in mqtt_app.c):
 * mqtt_app_publish() rejects a message at or above it, so a record that were
 * shorter than the client's bound would silently truncate a document the real
 * transport delivers whole. */
#ifndef CONFIG_MQTT_APP_MESSAGE_MAX_LEN
#define CONFIG_MQTT_APP_MESSAGE_MAX_LEN 1536
#endif
#define MOCK_MAX_MSG_LEN   CONFIG_MQTT_APP_MESSAGE_MAX_LEN

typedef struct {
    char topic[MOCK_MAX_TOPIC_LEN];
    char message[MOCK_MAX_MSG_LEN];
    int  qos;
    /* Retain flag of the publication (mqtt_app_publish()); false for a
     * publication through mqtt_app_post_data(). */
    bool retain;
} mock_publish_record_t;

typedef struct {
    char topic[MOCK_MAX_TOPIC_LEN];
    int qos;
} mock_subscribe_record_t;

/* Observation of the broker last will registered through mqtt_app_set_will().
 * `active` is false after a clear (mqtt_app_set_will(NULL)) or before the first
 * registration, and `topic`/`payload` keep the last registered values so a
 * test can assert both what was registered and that it was cleared. */
typedef struct {
    bool active;
    char topic[MOCK_MAX_TOPIC_LEN];
    char payload[MOCK_MAX_MSG_LEN];
    int qos;
    bool retain;
} mock_will_record_t;

/* Observation of the verified-TLS apply (mqtt_config_apply_verified()).  The
 * double keeps an owned copy of the last request, the number of applies and the
 * status it answered with, so a test can assert both the contract values the
 * integration handed to the transport and that a second init() re-applied the
 * same material instead of dropping it. */
#define MOCK_VERIFIED_PATH_LEN 160

typedef struct {
    bool called;
    int apply_count;
    mqtt_verified_config_status_t status;
    char address[MOCK_MAX_TOPIC_LEN];
    char client_id[MOCK_MAX_TOPIC_LEN];
    char username[MOCK_MAX_TOPIC_LEN];
    char password[MOCK_MAX_TOPIC_LEN];
    char ca_path[MOCK_VERIFIED_PATH_LEN];
    char client_cert_path[MOCK_VERIFIED_PATH_LEN];
    char client_key_path[MOCK_VERIFIED_PATH_LEN];
} mock_verified_record_t;

/* Globals for test inspection */
extern mock_publish_record_t mock_publishes[];
extern int mock_publish_count;
extern mock_subscribe_record_t mock_subscribes[];
extern int mock_subscribe_count;
extern bool mock_connected;
extern int mock_deinit_count;
extern mqtt_connection_policy_t mock_connection_policy;
extern int mock_suback_count;
extern int mock_puback_count;
extern int mock_subscription_replay_count;
extern mock_will_record_t mock_will;
extern int mock_will_set_count;
extern int mock_will_clear_count;
extern mock_will_record_t mock_will_at_init;
extern mock_verified_record_t mock_verified;
extern mqtt_config_validation_callback_t mock_config_validator;

/* Reset all mock state */
void mqtt_app_mock_reset(void);

/* Number of publications recorded so far.
 *
 * The publication log may also be written by components that publish from a
 * thread of their own, so a test that inspects it while such a thread runs
 * reads it through these accessors instead of the mock_publishes and
 * mock_publish_count globals: both take the lock the mock publishes under. */
int mqtt_app_mock_publish_count(void);

/* Copy the publication at @p index into @p out; false when the index is not a
 * recorded publication. */
bool mqtt_app_mock_publish_at(int index, mock_publish_record_t *out);

/* Simulate receiving a message on a subscribed topic */
void mqtt_app_mock_deliver_message(const char *topic, const char *payload,
                                   size_t payload_len);

/* Simulate transport lifecycle events */
void mqtt_app_mock_simulate_connect(void);
void mqtt_app_mock_simulate_remote_disconnect(void);
void mqtt_app_mock_simulate_error_disconnect(void);
void mqtt_app_mock_simulate_connect_failure(mqtt_connect_failure_reason_t reason);

void mqtt_app_mock_schedule_message(const char *topic, const char *payload,
                    size_t payload_len, uint32_t delay_ms);
void mqtt_app_mock_advance_time_ms(uint32_t elapsed_ms);
void mqtt_app_mock_set_auto_suback(bool enabled, uint32_t delay_ms);
void mqtt_app_mock_set_auto_puback(bool enabled, uint32_t delay_ms);
void mqtt_app_mock_set_replay_subscriptions_on_connect(bool enabled);
void mqtt_app_mock_set_verified_config(bool current);
void mqtt_app_mock_set_verified_apply_status(mqtt_verified_config_status_t status);

/* Inject a rejection of the next mqtt_app_set_will() registrations (NULL still
 * clears), so a test can verify that a session without its last will is never
 * started. */
void mqtt_app_mock_set_will_failure(bool fail);

/* Make the broker refuse the subscription of exactly @p topic (NULL: refuse
 * nothing), as mqtt_app_subscription_state() then reports. */
void mqtt_app_mock_set_refused_topic(const char *topic);

/* Bound how many publications the mock accepts from now on: a negative budget
 * is unlimited, 0 refuses every publication and a positive value accepts that
 * many and then refuses the rest. It models the bounded command queue of the
 * real transport when a callback cannot drain it. */
void mqtt_app_mock_set_publish_budget(int budget);

/* Model a session that is dropping: publications are accepted and recorded,
 * but the transport thread discards them, so the broker never gets them. A
 * tracked one stays pending until the disconnect reports it lost. */
void mqtt_app_mock_set_link_dropping(bool dropping);

/* Withhold the PUBACK of tracked publications: they stay pending until a
 * disconnect. Otherwise a tracked publication is delivered at once. */
void mqtt_app_mock_set_hold_pubacks(bool hold);
/* Tracked publications the mock still holds room for: neither released nor
 * read as finished. */
int mqtt_app_mock_tracked_in_use(void);
/* Report the oldest pending tracked publication as lost. */
void mqtt_app_mock_lose_oldest_tracked(void);

/* Park the next successful publication of @p topic: the publish blocks after
 * its record was written (so a reader sees it) and before it returns, until
 * mqtt_app_mock_release_publish_park() is called. A test uses this to hold a
 * component's own publication thread between the publication and the
 * bookkeeping that follows it, and to interleave an API call with it. */
void mqtt_app_mock_arm_publish_park(const char *topic);
bool mqtt_app_mock_publish_parked(void);
void mqtt_app_mock_release_publish_park(void);

#endif /* MQTT_APP_MOCK_H */
