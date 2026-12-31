/**
 *******************************************************************************
 * @file    mqtt_app_mock.c
 * @brief   Mock implementation of mqtt_app for ThingsBoard unit tests
 *******************************************************************************
 */

#include "mqtt_app.h"
#include "mqtt_app_mock.h"
#include "mqtt_config.h"

#include <pthread.h>
#include <string.h>
#include <stdio.h>

/* Mock state */
mock_publish_record_t mock_publishes[MOCK_MAX_PUBLISHES];
int mock_publish_count = 0;
mock_subscribe_record_t mock_subscribes[MOCK_MAX_PUBLISHES];
int mock_subscribe_count = 0;
bool mock_connected = false;
int mock_deinit_count = 0;
mqtt_connection_policy_t mock_connection_policy = {
    .keepalive_sec = 60,
    .reconnect_initial_delay_ms = 30000,
    .reconnect_max_delay_ms = 300000,
    .reconnect_exponential_backoff = false,
};
int mock_suback_count = 0;
int mock_puback_count = 0;
int mock_subscription_replay_count = 0;
mock_will_record_t mock_will;
int mock_will_set_count = 0;
int mock_will_clear_count = 0;
mock_will_record_t mock_will_at_init;
mock_verified_record_t mock_verified;
mqtt_config_validation_callback_t mock_config_validator = NULL;

static bool s_will_failure_enabled = false;
static char s_refused_topic[MOCK_MAX_TOPIC_LEN];
static int s_publish_budget = -1;
static bool s_link_dropping;
static bool s_hold_pubacks;
/* States of the tracked publications; the ticket is the index plus one. */
#define MOCK_MAX_TICKETS 256
static mqtt_publish_state_t s_tickets[MOCK_MAX_TICKETS];
static bool s_ticket_live[MOCK_MAX_TICKETS];
static int s_ticket_count;


/* Publish park: a test that must observe a publication in flight arms a park
 * on one topic, and the next successful publish of that topic blocks (after
 * its record was written, before it returns) until the test releases it. It
 * parks exactly once, so the publications that follow run freely. Used to
 * interleave a component's API call with a publication of its own timer or
 * transport thread deterministically. */
static pthread_mutex_t s_park_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_park_cond = PTHREAD_COND_INITIALIZER;
static bool s_park_armed = false;
static bool s_park_active = false;
static bool s_park_release = false;
static char s_park_topic[MOCK_MAX_TOPIC_LEN];

void mqtt_app_mock_arm_publish_park(const char *topic)
{
    if (topic == NULL) {
        return;
    }
    pthread_mutex_lock(&s_park_lock);
    s_park_armed = true;
    s_park_active = false;
    s_park_release = false;
    strncpy(s_park_topic, topic, sizeof(s_park_topic) - 1);
    s_park_topic[sizeof(s_park_topic) - 1] = '\0';
    pthread_mutex_unlock(&s_park_lock);
}

bool mqtt_app_mock_publish_parked(void)
{
    bool active;

    pthread_mutex_lock(&s_park_lock);
    active = s_park_active;
    pthread_mutex_unlock(&s_park_lock);
    return active;
}

void mqtt_app_mock_release_publish_park(void)
{
    pthread_mutex_lock(&s_park_lock);
    s_park_release = true;
    pthread_cond_broadcast(&s_park_cond);
    pthread_mutex_unlock(&s_park_lock);
}

static void park_publish_if_armed(const char *topic)
{
    pthread_mutex_lock(&s_park_lock);
    if (s_park_armed && strcmp(topic, s_park_topic) == 0) {
        s_park_armed = false;
        s_park_active = true;
        while (!s_park_release) {
            pthread_cond_wait(&s_park_cond, &s_park_lock);
        }
        s_park_active = false;
    }
    pthread_mutex_unlock(&s_park_lock);
}

/* A component under test may publish from a thread of its own, so the
 * publication log is guarded: the record is filled in before the count that
 * publishes it, under the same mutex a reader takes, so no reader sees a
 * half-written record. */
static pthread_mutex_t s_publish_lock = PTHREAD_MUTEX_INITIALIZER;

static void lose_pending_tickets(void)
{
    pthread_mutex_lock(&s_publish_lock);
    for (int i = 0; i < s_ticket_count; i++) {
        if (s_tickets[i] == MQTT_PUBLISH_PENDING) {
            s_tickets[i] = MQTT_PUBLISH_LOST;
        }
    }
    pthread_mutex_unlock(&s_publish_lock);
}

static mqtt_connect_callback_t s_connect_cb = NULL;
static mqtt_disconnect_callback_t s_disconnect_cb = NULL;
static mqtt_connect_failure_callback_t s_connect_failure_cb = NULL;
static bool s_config_initialized;
static bool s_verified_config_current;

#define MOCK_MAX_SUBS 16
#define MOCK_MAX_EVENTS 32
static struct {
    char topic[MOCK_MAX_TOPIC_LEN];
    mqtt_message_callback_t callback;
    int qos;
    bool active;
    bool persistent;
} s_subscriptions[MOCK_MAX_SUBS];

typedef enum {
    MOCK_EVENT_NONE = 0,
    MOCK_EVENT_MESSAGE,
    MOCK_EVENT_SUBACK,
    MOCK_EVENT_PUBACK,
} mock_event_type_t;

static struct {
    mock_event_type_t type;
    bool active;
    uint32_t due_ms;
    char topic[MOCK_MAX_TOPIC_LEN];
    char payload[MOCK_MAX_MSG_LEN];
    size_t payload_len;
} s_events[MOCK_MAX_EVENTS];

static bool s_auto_suback_enabled = false;
static bool s_auto_puback_enabled = false;
static uint32_t s_auto_suback_delay_ms = 0;
static uint32_t s_auto_puback_delay_ms = 0;
static bool s_replay_subscriptions_on_connect = false;
static uint32_t s_mock_time_ms = 0;
static bool s_has_connected_once = false;

static void schedule_event(mock_event_type_t type, const char *topic,
                           const char *payload, size_t payload_len,
                           uint32_t delay_ms)
{
    for (int i = 0; i < MOCK_MAX_EVENTS; i++) {
        if (s_events[i].active) {
            continue;
        }

        s_events[i].type = type;
        s_events[i].active = true;
        s_events[i].due_ms = s_mock_time_ms + delay_ms;
        s_events[i].payload_len = payload_len;
        s_events[i].topic[0] = '\0';
        s_events[i].payload[0] = '\0';

        if (topic != NULL) {
            strncpy(s_events[i].topic, topic, sizeof(s_events[i].topic) - 1);
            s_events[i].topic[sizeof(s_events[i].topic) - 1] = '\0';
        }
        if (payload != NULL && payload_len > 0) {
            size_t copy_len = payload_len < sizeof(s_events[i].payload) - 1 ?
                payload_len : sizeof(s_events[i].payload) - 1;
            memcpy(s_events[i].payload, payload, copy_len);
            s_events[i].payload[copy_len] = '\0';
            s_events[i].payload_len = copy_len;
        }
        return;
    }
}

static void replay_subscriptions_if_enabled(void)
{
    if (!s_replay_subscriptions_on_connect) {
        return;
    }

    for (int i = 0; i < MOCK_MAX_SUBS; i++) {
        if (!s_subscriptions[i].active) {
            continue;
        }
        if (mock_subscribe_count < MOCK_MAX_PUBLISHES) {
            strncpy(mock_subscribes[mock_subscribe_count].topic,
                    s_subscriptions[i].topic, MOCK_MAX_TOPIC_LEN - 1);
            mock_subscribes[mock_subscribe_count]
            .topic[MOCK_MAX_TOPIC_LEN - 1] = '\0';
            mock_subscribes[mock_subscribe_count].qos =
                s_subscriptions[i].qos;
            mock_subscribe_count++;
            mock_subscription_replay_count++;
        }
    }
}

void mqtt_app_mock_set_link_dropping(bool dropping)
{
    pthread_mutex_lock(&s_publish_lock);
    s_link_dropping = dropping;
    pthread_mutex_unlock(&s_publish_lock);
}

void mqtt_app_mock_set_hold_pubacks(bool hold)
{
    pthread_mutex_lock(&s_publish_lock);
    s_hold_pubacks = hold;
    pthread_mutex_unlock(&s_publish_lock);
}

bool mqtt_app_publish_tracked(const char *topic, const char *message,
                              bool retain, mqtt_publish_ticket_t *out_ticket)
{
    if (out_ticket == NULL || s_ticket_count >= MOCK_MAX_TICKETS ||
        !mqtt_app_publish(topic, message, 1, retain)) {
        return false;
    }
    pthread_mutex_lock(&s_publish_lock);
    s_ticket_live[s_ticket_count] = true;
    s_tickets[s_ticket_count] = s_link_dropping || s_hold_pubacks
                                    ? MQTT_PUBLISH_PENDING
                                    : MQTT_PUBLISH_DELIVERED;
    *out_ticket = (mqtt_publish_ticket_t)++s_ticket_count;
    pthread_mutex_unlock(&s_publish_lock);
    return true;
}

mqtt_publish_state_t mqtt_app_publish_state(mqtt_publish_ticket_t ticket)
{
    mqtt_publish_state_t state = MQTT_PUBLISH_LOST;

    pthread_mutex_lock(&s_publish_lock);
    if (ticket != 0 && ticket <= (mqtt_publish_ticket_t)s_ticket_count &&
        s_ticket_live[ticket - 1]) {
        state = s_tickets[ticket - 1];
        s_ticket_live[ticket - 1] = state == MQTT_PUBLISH_PENDING;
    }
    pthread_mutex_unlock(&s_publish_lock);
    return state;
}

void mqtt_app_publish_release(mqtt_publish_ticket_t ticket)
{
    pthread_mutex_lock(&s_publish_lock);
    if (ticket != 0 && ticket <= (mqtt_publish_ticket_t)s_ticket_count) {
        s_ticket_live[ticket - 1] = false;
    }
    pthread_mutex_unlock(&s_publish_lock);
}

int mqtt_app_mock_tracked_in_use(void)
{
    int in_use = 0;

    pthread_mutex_lock(&s_publish_lock);
    for (int i = 0; i < s_ticket_count; i++) {
        in_use += s_ticket_live[i] ? 1 : 0;
    }
    pthread_mutex_unlock(&s_publish_lock);
    return in_use;
}

void mqtt_app_mock_lose_oldest_tracked(void)
{
    pthread_mutex_lock(&s_publish_lock);
    for (int i = 0; i < s_ticket_count; i++) {
        if (s_ticket_live[i] && s_tickets[i] == MQTT_PUBLISH_PENDING) {
            s_tickets[i] = MQTT_PUBLISH_LOST;
            break;
        }
    }
    pthread_mutex_unlock(&s_publish_lock);
}

void mqtt_app_mock_reset(void)
{
    pthread_mutex_lock(&s_publish_lock);
    mock_publish_count = 0;
    memset(mock_publishes, 0, sizeof(mock_publishes));
    pthread_mutex_unlock(&s_publish_lock);
    mock_subscribe_count = 0;
    mock_connected = false;
    mock_deinit_count = 0;
    mock_suback_count = 0;
    mock_puback_count = 0;
    mock_subscription_replay_count = 0;
    s_connect_cb = NULL;
    s_disconnect_cb = NULL;
    s_connect_failure_cb = NULL;
    s_auto_suback_enabled = false;
    s_auto_puback_enabled = false;
    s_auto_suback_delay_ms = 0;
    s_auto_puback_delay_ms = 0;
    s_replay_subscriptions_on_connect = false;
    s_mock_time_ms = 0;
    s_has_connected_once = false;
    s_config_initialized = false;
    s_verified_config_current = false;
    mock_will_set_count = 0;
    mock_will_clear_count = 0;
    s_will_failure_enabled = false;
    s_refused_topic[0] = '\0';
    pthread_mutex_lock(&s_publish_lock);
    s_publish_budget = -1;
    s_link_dropping = false;
    s_hold_pubacks = false;
    s_ticket_count = 0;
    pthread_mutex_unlock(&s_publish_lock);
    /* A park that is still armed or held would block the next test's
     * publications, so it is disarmed and a parked one is released. */
    pthread_mutex_lock(&s_park_lock);
    s_park_armed = false;
    s_park_release = true;
    pthread_cond_broadcast(&s_park_cond);
    pthread_mutex_unlock(&s_park_lock);
    memset(&mock_will, 0, sizeof(mock_will));
    memset(&mock_will_at_init, 0, sizeof(mock_will_at_init));
    memset(&mock_verified, 0, sizeof(mock_verified));
    mock_config_validator = NULL;
    memset(mock_subscribes, 0, sizeof(mock_subscribes));
    memset(s_subscriptions, 0, sizeof(s_subscriptions));
    memset(s_events, 0, sizeof(s_events));
}

void mqtt_app_mock_deliver_message(const char *topic, const char *payload,
                                   size_t payload_len)
{
    for (int i = 0; i < MOCK_MAX_SUBS; i++) {
        if (!s_subscriptions[i].active) {
            continue;
        }
        /* Simple wildcard matching for MQTT '+' */
        const char *sub = s_subscriptions[i].topic;
        const char *t = topic;

        bool match = true;
        while (*sub && *t) {
            if (*sub == '+') {
                /* Skip one level in topic */
                while (*t && *t != '/') {
                    t++;
                }
                sub++;
                continue;
            }
            if (*sub != *t) {
                match = false;
                break;
            }
            sub++;
            t++;
        }
        if (*sub == '+' && !*t) {
            sub++;
        }
        if (*sub || *t) {
            match = false;
        }

        if (match && s_subscriptions[i].callback != NULL) {
            s_subscriptions[i].callback(topic, payload, payload_len);
        }
    }
}

/* --- mqtt_app.h mock implementation --- */

void mqtt_app_init(void)
{
    /* The will is a CONNECT property: record what the session would carry at
     * connect time, so a test can assert the registration happened before the
     * first connect (an integration that registers too late is visible). */
    mock_will_at_init = mock_will;
    mock_connected = true;
    s_has_connected_once = true;
    if (s_connect_cb) {
        s_connect_cb();
    }
}

void mqtt_app_deinit(void)
{
    bool was_connected = mock_connected;
    mock_deinit_count++;
    mock_connected = false;
    lose_pending_tickets();
    if (was_connected && s_disconnect_cb) {
        s_disconnect_cb(MQTT_DISCONNECT_REASON_EXPLICIT);
    }
}

bool mqtt_app_post_data(const char *topic, const char *message, int qos)
{
    return mqtt_app_publish(topic, message, qos, false);
}

bool mqtt_app_publish(const char *topic, const char *message, int qos,
                      bool retain)
{
    if (!mock_connected || topic == NULL || message == NULL) {
        return false;
    }
    if (qos != 0 && qos != 1) {
        return false;
    }
    if (strlen(topic) >= MOCK_MAX_TOPIC_LEN ||
        strlen(message) >= MOCK_MAX_MSG_LEN) {
        return false;
    }
    pthread_mutex_lock(&s_publish_lock);

    if (s_publish_budget == 0) {
        pthread_mutex_unlock(&s_publish_lock);
        return false;
    }
    if (s_publish_budget > 0) {
        s_publish_budget--;
    }
    if (mock_publish_count >= MOCK_MAX_PUBLISHES) {
        pthread_mutex_unlock(&s_publish_lock);
        return false;
    }

    mock_publish_record_t *rec = &mock_publishes[mock_publish_count];
    strncpy(rec->topic, topic, MOCK_MAX_TOPIC_LEN - 1);
    rec->topic[MOCK_MAX_TOPIC_LEN - 1] = '\0';
    strncpy(rec->message, message, MOCK_MAX_MSG_LEN - 1);
    rec->message[MOCK_MAX_MSG_LEN - 1] = '\0';
    rec->qos = qos;
    rec->retain = retain;

    /* The count publishes the record: a reader that takes the lock sees
     * either no record or a complete one. */
    mock_publish_count++;

    pthread_mutex_unlock(&s_publish_lock);

    /* The park blocks after the record was published, so a test can hold the
     * caller between its publication and the bookkeeping that follows. */
    park_publish_if_armed(topic);

    if (s_auto_puback_enabled) {
        schedule_event(MOCK_EVENT_PUBACK, NULL, NULL, 0,
                       s_auto_puback_delay_ms);
    }
    return true;
}

int mqtt_app_mock_publish_count(void)
{
    int count;

    pthread_mutex_lock(&s_publish_lock);
    count = mock_publish_count;
    pthread_mutex_unlock(&s_publish_lock);

    return count;
}

bool mqtt_app_mock_publish_at(int index, mock_publish_record_t *out)
{
    if (out == NULL) {
        return false;
    }

    pthread_mutex_lock(&s_publish_lock);
    if (index < 0 || index >= mock_publish_count) {
        pthread_mutex_unlock(&s_publish_lock);
        return false;
    }
    *out = mock_publishes[index];
    pthread_mutex_unlock(&s_publish_lock);

    return true;
}

bool mqtt_app_is_connected(void)
{
    return mock_connected;
}

bool mqtt_app_subscribe(const char *topic, int qos,
                        mqtt_message_callback_t callback, uint32_t timeout_ms)
{
    (void)timeout_ms;

    for (int i = 0; i < MOCK_MAX_SUBS; i++) {
        if (!s_subscriptions[i].active) {
            strncpy(s_subscriptions[i].topic, topic, MOCK_MAX_TOPIC_LEN - 1);
            s_subscriptions[i].topic[MOCK_MAX_TOPIC_LEN - 1] = '\0';
            s_subscriptions[i].callback = callback;
            s_subscriptions[i].qos = qos;
            s_subscriptions[i].persistent = false;
            s_subscriptions[i].active = true;

            if (mock_subscribe_count < MOCK_MAX_PUBLISHES) {
                strncpy(mock_subscribes[mock_subscribe_count].topic, topic,
                        MOCK_MAX_TOPIC_LEN - 1);
                mock_subscribes[mock_subscribe_count]
                    .topic[MOCK_MAX_TOPIC_LEN - 1] = '\0';
                mock_subscribes[mock_subscribe_count].qos = qos;
                mock_subscribe_count++;
            }

            if (s_auto_suback_enabled) {
                schedule_event(MOCK_EVENT_SUBACK, NULL, NULL, 0,
                               s_auto_suback_delay_ms);
            }
            return true;
        }
    }
    return false;
}

bool mqtt_app_subscribe_persistent(const char *topic, int qos,
                                   mqtt_message_callback_t callback)
{
    int slot = -1;

    if (topic == NULL || topic[0] == '\0' || callback == NULL ||
        strlen(topic) >= MOCK_MAX_TOPIC_LEN) {
        return false;
    }

    for (int i = 0; i < MOCK_MAX_SUBS; i++) {
        if (s_subscriptions[i].active &&
            strcmp(s_subscriptions[i].topic, topic) == 0) {
            slot = i;
            break;
        }
        if (!s_subscriptions[i].active && slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) {
        return false;
    }

    strncpy(s_subscriptions[slot].topic, topic, MOCK_MAX_TOPIC_LEN - 1);
    s_subscriptions[slot].topic[MOCK_MAX_TOPIC_LEN - 1] = '\0';
    s_subscriptions[slot].callback = callback;
    s_subscriptions[slot].qos = qos;
    s_subscriptions[slot].persistent = true;
    s_subscriptions[slot].active = true;

    if (mock_subscribe_count < MOCK_MAX_PUBLISHES) {
        strncpy(mock_subscribes[mock_subscribe_count].topic, topic,
                MOCK_MAX_TOPIC_LEN - 1);
        mock_subscribes[mock_subscribe_count].topic[MOCK_MAX_TOPIC_LEN - 1] =
            '\0';
        mock_subscribes[mock_subscribe_count].qos = qos;
        mock_subscribe_count++;
    }

    if (s_auto_suback_enabled) {
        schedule_event(MOCK_EVENT_SUBACK, NULL, NULL, 0,
                       s_auto_suback_delay_ms);
    }
    return true;
}

void mqtt_app_mock_set_refused_topic(const char *topic)
{
    (void)snprintf(s_refused_topic, sizeof(s_refused_topic), "%s",
                   topic != NULL ? topic : "");
}

mqtt_subscription_state_t mqtt_app_subscription_state(const char *topic)
{
    for (int i = 0; topic != NULL && i < MOCK_MAX_SUBS; i++) {
        if (s_subscriptions[i].active &&
            strcmp(s_subscriptions[i].topic, topic) == 0) {
            return strcmp(topic, s_refused_topic) == 0 ?
                       MQTT_SUBSCRIPTION_REFUSED :
                       MQTT_SUBSCRIPTION_ACTIVE;
        }
    }
    return MQTT_SUBSCRIPTION_NONE;
}

bool mqtt_app_unsubscribe(const char *topic, uint32_t timeout_ms)
{
    (void)timeout_ms;
    for (int i = 0; i < MOCK_MAX_SUBS; i++) {
        if (s_subscriptions[i].active &&
            strcmp(s_subscriptions[i].topic, topic) == 0) {
            s_subscriptions[i].active = false;
            return true;
        }
    }
    return false;
}

bool mqtt_app_unsubscribe_persistent(const char *topic)
{
    if (topic == NULL || topic[0] == '\0') {
        return false;
    }
    for (int i = 0; i < MOCK_MAX_SUBS; i++) {
        if (s_subscriptions[i].active && s_subscriptions[i].persistent &&
            strcmp(s_subscriptions[i].topic, topic) == 0) {
            s_subscriptions[i].active = false;
            s_subscriptions[i].persistent = false;
            return true;
        }
    }
    return false;
}

void mqtt_app_set_connect_callback(mqtt_connect_callback_t cb)
{
    s_connect_cb = cb;
}

void mqtt_app_set_disconnect_callback(mqtt_disconnect_callback_t cb)
{
    s_disconnect_cb = cb;
}

void mqtt_app_set_connect_failure_callback(mqtt_connect_failure_callback_t cb)
{
    s_connect_failure_cb = cb;
}

void mqtt_app_set_config_validation_callback(
    mqtt_config_validation_callback_t cb)
{
    /* The double records the registration so a suite can assert that the
     * verified apply registered the configuration owner's gate (and that a
     * plaintext session did not). */
    mock_config_validator = cb;
}

void mqtt_app_mock_set_will_failure(bool fail)
{
    s_will_failure_enabled = fail;
}

void mqtt_app_mock_set_publish_budget(int budget)
{
    pthread_mutex_lock(&s_publish_lock);
    s_publish_budget = budget;
    pthread_mutex_unlock(&s_publish_lock);
}

bool mqtt_app_set_will(const mqtt_will_t *will)
{
    /* Mirrors the contract of the real setter: the strings are copied into
     * owned buffers, a malformed description is rejected without touching the
     * registered will, and NULL clears it. */
    if (will != NULL) {
        size_t topic_len;

        if (s_will_failure_enabled) {
            return false;
        }
        if (will->topic == NULL) {
            return false;
        }
        topic_len = strlen(will->topic);
        if (topic_len == 0 || topic_len > MQTT_APP_WILL_TOPIC_MAX_LEN ||
            (will->payload != NULL &&
             strlen(will->payload) > MQTT_APP_WILL_PAYLOAD_MAX_LEN) ||
            (will->qos != 0 && will->qos != 1)) {
            return false;
        }
    }

    memset(&mock_will, 0, sizeof(mock_will));
    if (will == NULL) {
        mock_will_clear_count++;
        return true;
    }

    strncpy(mock_will.topic, will->topic, sizeof(mock_will.topic) - 1);
    if (will->payload != NULL) {
        strncpy(mock_will.payload, will->payload,
                sizeof(mock_will.payload) - 1);
    }
    mock_will.qos = will->qos;
    mock_will.retain = will->retain;
    mock_will.active = true;
    mock_will_set_count++;
    return true;
}

void mqtt_app_set_connection_policy(const mqtt_connection_policy_t *policy)
{
    if (policy != NULL) {
        mock_connection_policy = *policy;
    }
}

void mqtt_app_mock_simulate_connect(void)
{
    bool replay = s_has_connected_once && !mock_connected;
    mock_connected = true;
    s_has_connected_once = true;
    if (s_connect_cb) {
        s_connect_cb();
    }
    if (replay) {
        replay_subscriptions_if_enabled();
    }
}

void mqtt_app_mock_simulate_remote_disconnect(void)
{
    bool was_connected = mock_connected;
    mock_connected = false;
    lose_pending_tickets();
    if (was_connected && s_disconnect_cb) {
        s_disconnect_cb(MQTT_DISCONNECT_REASON_REMOTE_CLOSE);
    }
}

void mqtt_app_mock_simulate_error_disconnect(void)
{
    bool was_connected = mock_connected;
    mock_connected = false;
    lose_pending_tickets();
    if (was_connected && s_disconnect_cb) {
        s_disconnect_cb(MQTT_DISCONNECT_REASON_ERROR);
    }
}

void mqtt_app_mock_simulate_connect_failure(mqtt_connect_failure_reason_t reason)
{
    if (s_connect_failure_cb) {
        s_connect_failure_cb(reason);
    }
}

void mqtt_app_mock_schedule_message(const char *topic, const char *payload,
                                    size_t payload_len, uint32_t delay_ms)
{
    schedule_event(MOCK_EVENT_MESSAGE, topic, payload, payload_len, delay_ms);
}

void mqtt_app_mock_advance_time_ms(uint32_t elapsed_ms)
{
    s_mock_time_ms += elapsed_ms;

    bool progressed;
    do {
        progressed = false;
        for (int i = 0; i < MOCK_MAX_EVENTS; i++) {
            if (!s_events[i].active || s_events[i].due_ms > s_mock_time_ms) {
                continue;
            }

            mock_event_type_t type = s_events[i].type;
            char topic[MOCK_MAX_TOPIC_LEN];
            char payload[MOCK_MAX_MSG_LEN];
            size_t payload_len = s_events[i].payload_len;
            strncpy(topic, s_events[i].topic, sizeof(topic) - 1);
            topic[sizeof(topic) - 1] = '\0';
            strncpy(payload, s_events[i].payload, sizeof(payload) - 1);
            payload[sizeof(payload) - 1] = '\0';

            memset(&s_events[i], 0, sizeof(s_events[i]));
            progressed = true;

            switch (type) {
            case MOCK_EVENT_MESSAGE:
                mqtt_app_mock_deliver_message(topic, payload, payload_len);
                break;
            case MOCK_EVENT_SUBACK:
                mock_suback_count++;
                break;
            case MOCK_EVENT_PUBACK:
                mock_puback_count++;
                break;
            default:
                break;
            }
        }
    } while (progressed);
}

void mqtt_app_mock_set_auto_suback(bool enabled, uint32_t delay_ms)
{
    s_auto_suback_enabled = enabled;
    s_auto_suback_delay_ms = delay_ms;
}

void mqtt_app_mock_set_auto_puback(bool enabled, uint32_t delay_ms)
{
    s_auto_puback_enabled = enabled;
    s_auto_puback_delay_ms = delay_ms;
}

void mqtt_app_mock_set_replay_subscriptions_on_connect(bool enabled)
{
    s_replay_subscriptions_on_connect = enabled;
}

/* --- mqtt_config.h mock implementation --- */
/*
 * Compiled out when MQTT_APP_MOCK_REAL_CONFIG is defined: the verified
 * transport suite links the *real* mqtt_config codec (the one that resolves
 * the certificate paths and keeps the verified snapshot) against this
 * mqtt_app double, so the two must never define the same symbols.
 */
#ifndef MQTT_APP_MOCK_REAL_CONFIG

static char s_cfg_address[256] = {0};
static char s_cfg_username[128] = {0};
static char s_cfg_password[128] = {0};
static char s_cfg_client_id[128] = {0};
static bool s_cfg_ssl = false;
static bool s_cfg_skip_verify = false;
typedef struct {
    mqtt_cert_source_t source;
    char value[512];
} mock_cert_cfg_t;
static mock_cert_cfg_t s_cfg_cert = {0};
static mock_cert_cfg_t s_cfg_client_cert = {0};
static mock_cert_cfg_t s_cfg_client_key = {0};
static mock_cert_cfg_t *get_cert_cfg(mqtt_config_value_t key)
{
    switch (key) {
    case MQTT_CONFIG_VALUE_CERT:
        return &s_cfg_cert;
    case MQTT_CONFIG_VALUE_CLIENT_CERT:
        return &s_cfg_client_cert;
    case MQTT_CONFIG_VALUE_CLIENT_KEY:
        return &s_cfg_client_key;
    default:
        return NULL;
    }
}

void mqtt_config_init(void)
{
    if (s_config_initialized) {
        return;
    }
    s_config_initialized = true;
    memset(s_cfg_address, 0, sizeof(s_cfg_address));
    memset(s_cfg_username, 0, sizeof(s_cfg_username));
    memset(s_cfg_password, 0, sizeof(s_cfg_password));
    memset(s_cfg_client_id, 0, sizeof(s_cfg_client_id));
    s_cfg_ssl = false;
    s_cfg_skip_verify = false;
    memset(&s_cfg_cert, 0, sizeof(s_cfg_cert));
    memset(&s_cfg_client_cert, 0, sizeof(s_cfg_client_cert));
    memset(&s_cfg_client_key, 0, sizeof(s_cfg_client_key));
}

bool mqtt_config_set_string(const char *string, mqtt_config_value_t key)
{
    switch (key) {
    case MQTT_CONFIG_VALUE_ADDRESS:
        strncpy(s_cfg_address, string, sizeof(s_cfg_address) - 1);
        s_cfg_address[sizeof(s_cfg_address) - 1] = '\0';
        return true;
    case MQTT_CONFIG_VALUE_USERNAME:
        strncpy(s_cfg_username, string, sizeof(s_cfg_username) - 1);
        s_cfg_username[sizeof(s_cfg_username) - 1] = '\0';
        return true;
    case MQTT_CONFIG_VALUE_PASSWORD:
        strncpy(s_cfg_password, string, sizeof(s_cfg_password) - 1);
        s_cfg_password[sizeof(s_cfg_password) - 1] = '\0';
        return true;
    case MQTT_CONFIG_VALUE_CLIENT_ID:
        strncpy(s_cfg_client_id, string, sizeof(s_cfg_client_id) - 1);
        s_cfg_client_id[sizeof(s_cfg_client_id) - 1] = '\0';
        return true;
    default:
        return false;
    }
}

bool mqtt_config_set_bool(bool value, mqtt_config_value_t key)
{
    switch (key) {
    case MQTT_CONFIG_VALUE_SSL:
        s_cfg_ssl = value;
        return true;
    case MQTT_CONFIG_VALUE_SKIP_VERIFY:
        s_cfg_skip_verify = value;
        return true;
    default:
        return false;
    }
}

bool mqtt_config_set_cert_source(mqtt_cert_source_t source, const char *value,
                                 mqtt_config_value_t key)
{
    mock_cert_cfg_t *cfg = get_cert_cfg(key);
    if (cfg == NULL) {
        return false;
    }

    cfg->source = source;
    cfg->value[0] = '\0';
    if (value != NULL) {
        strncpy(cfg->value, value, sizeof(cfg->value) - 1);
        cfg->value[sizeof(cfg->value) - 1] = '\0';
    }
    return true;
}

bool mqtt_config_get_bool(bool *value, mqtt_config_value_t key)
{
    if (value == NULL) {
        return false;
    }

    switch (key) {
    case MQTT_CONFIG_VALUE_SSL:
        *value = s_cfg_ssl;
        return true;
    case MQTT_CONFIG_VALUE_SKIP_VERIFY:
        *value = s_cfg_skip_verify;
        return true;
    default:
        return false;
    }
}

const char *mqtt_config_get_string(mqtt_config_value_t key)
{
    switch (key) {
    case MQTT_CONFIG_VALUE_ADDRESS:
        return s_cfg_address;
    case MQTT_CONFIG_VALUE_USERNAME:
        return s_cfg_username;
    case MQTT_CONFIG_VALUE_PASSWORD:
        return s_cfg_password;
    case MQTT_CONFIG_VALUE_CLIENT_ID:
        return s_cfg_client_id;
    default:
        return "";
    }
}

const char *mqtt_config_get_cert(mqtt_config_value_t key)
{
    mock_cert_cfg_t *cfg = get_cert_cfg(key);
    if (cfg == NULL) {
        return "";
    }
    return cfg->value;
}

bool mqtt_config_get_cert_source(mqtt_cert_source_t *source, const char **value,
                                 mqtt_config_value_t key)
{
    mock_cert_cfg_t *cfg = get_cert_cfg(key);
    if (cfg == NULL) {
        return false;
    }

    if (source != NULL) {
        *source = cfg->source;
    }
    if (value != NULL) {
        *value = cfg->value;
    }
    return true;
}

bool mqtt_config_save(void)
{
    return true;
}

void mqtt_config_set_callback(mqtt_apply_config_cb cb)
{
    (void)cb;
}

bool mqtt_config_verified_is_current(void)
{
    return s_verified_config_current;
}

/* Status the next verified apply answers with. The default mirrors the real
 * codec for a well-formed request. */
static mqtt_verified_config_status_t s_verified_apply_status =
    MQTT_VERIFIED_CONFIG_OK;

/* Stand-in configuration-owner gate of the double: approved only while the
 * applied verified snapshot is current, exactly like the real gate. */
static bool s_validation_gate(const mqtt_config_snapshot_t *candidate)
{
    return candidate != NULL && s_verified_config_current;
}

/* Mirrors the observable contract of the real mqtt_config_apply_verified():
 * the request is recorded, the values are copied into the double's config so a
 * test can read them back through the regular getters, and a successful apply
 * registers the configuration-owner validation gate. */
mqtt_verified_config_status_t
mqtt_config_apply_verified(const mqtt_verified_config_t *verified)
{
    mock_verified.called = true;
    mock_verified.apply_count++;
    mock_verified.status = s_verified_apply_status;

    if (verified == NULL || s_verified_apply_status != MQTT_VERIFIED_CONFIG_OK) {
        return s_verified_apply_status;
    }

    /* The real codec refuses anything that is not a TLS endpoint with a CA. */
    if (verified->address == NULL || verified->client_id == NULL ||
        strncmp(verified->address, "mqtts://", 8) != 0 ||
        verified->ca_path == NULL || verified->ca_path[0] == '\0') {
        mock_verified.status = MQTT_VERIFIED_CONFIG_INVALID;
        return mock_verified.status;
    }

    mqtt_config_init();

    snprintf(mock_verified.address, sizeof(mock_verified.address), "%s",
             verified->address);
    snprintf(mock_verified.client_id, sizeof(mock_verified.client_id), "%s",
             verified->client_id);
    snprintf(mock_verified.username, sizeof(mock_verified.username), "%s",
             verified->username != NULL ? verified->username : "");
    snprintf(mock_verified.password, sizeof(mock_verified.password), "%s",
             verified->password != NULL ? verified->password : "");
    snprintf(mock_verified.ca_path, sizeof(mock_verified.ca_path), "%s",
             verified->ca_path);
    snprintf(mock_verified.client_cert_path,
             sizeof(mock_verified.client_cert_path), "%s",
             verified->client_cert_path != NULL ? verified->client_cert_path : "");
    snprintf(mock_verified.client_key_path,
             sizeof(mock_verified.client_key_path), "%s",
             verified->client_key_path != NULL ? verified->client_key_path : "");

    (void)mqtt_config_set_string(mock_verified.address,
                                 MQTT_CONFIG_VALUE_ADDRESS);
    (void)mqtt_config_set_string(mock_verified.client_id,
                                 MQTT_CONFIG_VALUE_CLIENT_ID);
    (void)mqtt_config_set_string(mock_verified.username,
                                 MQTT_CONFIG_VALUE_USERNAME);
    (void)mqtt_config_set_string(mock_verified.password,
                                 MQTT_CONFIG_VALUE_PASSWORD);
    (void)mqtt_config_set_bool(true, MQTT_CONFIG_VALUE_SSL);
    (void)mqtt_config_set_bool(false, MQTT_CONFIG_VALUE_SKIP_VERIFY);
    (void)mqtt_config_set_cert_source(MQTT_CERT_SOURCE_FILE_PATH,
                                      mock_verified.ca_path,
                                      MQTT_CONFIG_VALUE_CERT);
    if (mock_verified.client_cert_path[0] != '\0') {
        (void)mqtt_config_set_cert_source(MQTT_CERT_SOURCE_FILE_PATH,
                                          mock_verified.client_cert_path,
                                          MQTT_CONFIG_VALUE_CLIENT_CERT);
        (void)mqtt_config_set_cert_source(MQTT_CERT_SOURCE_FILE_PATH,
                                          mock_verified.client_key_path,
                                          MQTT_CONFIG_VALUE_CLIENT_KEY);
    }

    s_verified_config_current = true;
    mqtt_app_set_config_validation_callback(s_validation_gate);
    mock_verified.status = MQTT_VERIFIED_CONFIG_OK;
    return mock_verified.status;
}

void mqtt_config_invalidate_verified(void)
{
    s_verified_config_current = false;
    mqtt_app_set_config_validation_callback(NULL);
}

void mqtt_app_mock_set_verified_config(bool current)
{
    s_verified_config_current = current;
}

void mqtt_app_mock_set_verified_apply_status(mqtt_verified_config_status_t status)
{
    s_verified_apply_status = status;
}

#endif /* !MQTT_APP_MOCK_REAL_CONFIG */
