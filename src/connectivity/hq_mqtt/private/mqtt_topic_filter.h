/**
 *******************************************************************************
 * @file    mqtt_topic_filter.h
 * @brief   Internal MQTT topic filter matching
 *******************************************************************************
 *
 * Matching belongs to the protocol layer: a transport backend delivers raw
 * topic strings and the MQTT client decides which registered filter they
 * satisfy.  The helper is exposed inside the component (and to its unit
 * tests) so the matcher can be tested without a broker.
 *******************************************************************************
 */

#ifndef HQ_MQTT_TOPIC_FILTER_H
#define HQ_MQTT_TOPIC_FILTER_H

#include <stdbool.h>

/**
 * @brief Match an MQTT topic filter against a concrete topic name.
 *
 * '+' matches exactly one topic level (never across '/'), and '#' matches
 * the remaining levels, including the trailing "a/#" form that also matches
 * "a".  A filter without wildcards matches only the identical topic.
 */
bool mqtt_topic_matches(const char *filter, const char *topic);

#endif /* HQ_MQTT_TOPIC_FILTER_H */
