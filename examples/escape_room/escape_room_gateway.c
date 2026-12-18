/*
 * Escape-room gateway (POSIX reference).
 *
 * Tracks the puzzle nodes on CAN, sends the game-master heartbeat and bridges
 * node state and commands to MQTT (contracts/mqtt.asyncapi.yaml).
 *
 * Environment:
 *   ER_CAN_IFACE      CAN interface, default "vcan0"
 *   ER_MQTT_URL       broker, default "mqtt://127.0.0.1:1883"
 *   ER_SITE, ER_ROOM, ER_DEVICE_ID   topic ids, default "site1", "room1", "gw1"
 *   ER_GM_TIMEOUT_MS  0 (default): the gateway is the game master and always
 *                     sends the CAN heartbeat; otherwise it forwards only
 *                     while the MQTT game-master heartbeat is this fresh
 *   ER_RUN_SECONDS    exit after this many seconds, 0: run until a signal
 */

#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "er_gateway.h"
#include "hal_posix_can.h"
#include "mqtt_app.h"
#include "mongoose_process.h"
#include "mqtt_config.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10

static volatile sig_atomic_t s_stop;
static er_gateway_t s_gateway;

static void on_signal(int sig)
{
	(void)sig;
	s_stop = 1;
}

static const char *env_or(const char *name, const char *fallback)
{
	const char *value = getenv(name);

	return (value != NULL && value[0] != '\0') ? value : fallback;
}

static bool mqtt_publish(const char *topic, const char *payload, int qos,
			 bool retain, void *user)
{
	(void)user;
	/* mqtt_app_post_data() has no retain flag; see the README findings. */
	(void)retain;
	return mqtt_app_post_data(topic, payload, qos);
}

static void on_mqtt_message(const char *topic, const char *message,
			    size_t message_len)
{
	(void)er_gateway_on_mqtt_message(&s_gateway, topic, message, message_len);
}

/*
 * mqtt_app_subscribe() blocks until the SUBACK arrives, and the connect
 * callback runs on the MQTT task that delivers it: subscribing from there
 * times out. The callbacks only flag the change; the main loop subscribes.
 */
static atomic_bool s_need_subscribe;

static void on_mqtt_connected(void)
{
	atomic_store(&s_need_subscribe, true);
}

static void on_mqtt_disconnected(mqtt_disconnect_reason_t reason)
{
	(void)reason;
	atomic_store(&s_need_subscribe, false);
}

static void subscribe_if_needed(void)
{
	char filter[ER_GATEWAY_TOPIC_MAX];

	if (!atomic_load(&s_need_subscribe) || !mqtt_app_is_connected()) {
		return;
	}
	atomic_store(&s_need_subscribe, false);
	er_gateway_command_filter(&s_gateway, filter, sizeof(filter));
	if (!mqtt_app_subscribe(filter, 1, on_mqtt_message, 2000)) {
		atomic_store(&s_need_subscribe, true);
		return;
	}
	er_gateway_gm_heartbeat_filter(&s_gateway, filter, sizeof(filter));
	if (!mqtt_app_subscribe(filter, 0, on_mqtt_message, 2000)) {
		atomic_store(&s_need_subscribe, true);
		return;
	}
	printf("[er-gateway] MQTT connected, subscribed\n");
	fflush(stdout);
}

int main(void)
{
	static hq_can_t can;
	const char *iface = env_or("ER_CAN_IFACE", "vcan0");
	hq_can_config_t can_config;
	er_gateway_config_t config = { 0 };
	unsigned run_seconds = (unsigned)strtoul(env_or("ER_RUN_SECONDS", "0"),
						 NULL, 10);
	uint32_t start = osal_task_get_time_ms();

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	if (hal_posix_can_bind(0, iface) != HAL_OK) {
		fprintf(stderr, "[er-gateway] cannot bind CAN interface %s\n",
			iface);
		return 1;
	}
	hq_can_config_default(&can_config, 0);
	if (hq_can_init(&can, &can_config) != HQ_CAN_OK ||
	    hq_can_start(&can) != HQ_CAN_OK) {
		fprintf(stderr, "[er-gateway] CAN start failed\n");
		return 1;
	}

	config.can = &can;
	config.site_id = env_or("ER_SITE", "site1");
	config.room_id = env_or("ER_ROOM", "room1");
	config.device_id = env_or("ER_DEVICE_ID", "gw1");
	config.publish = mqtt_publish;
	config.gm_timeout_ms =
		(uint32_t)strtoul(env_or("ER_GM_TIMEOUT_MS", "0"), NULL, 10);
	if (!er_gateway_init(&s_gateway, &config)) {
		fprintf(stderr, "[er-gateway] gateway init failed\n");
		(void)hq_can_deinit(&can);
		return 1;
	}

	mqtt_config_init();
	(void)mqtt_config_set_string(env_or("ER_MQTT_URL",
					    "mqtt://127.0.0.1:1883"),
				     MQTT_CONFIG_VALUE_ADDRESS);
	(void)mqtt_config_set_string(config.device_id,
				     MQTT_CONFIG_VALUE_CLIENT_ID);
	(void)mqtt_config_set_bool(false, MQTT_CONFIG_VALUE_SSL);
	mqtt_app_set_connect_callback(on_mqtt_connected);
	mqtt_app_set_disconnect_callback(on_mqtt_disconnected);
	MongooseProcess_Init();
	mqtt_app_init();
	printf("[er-gateway] %s/%s/%s on %s, game master: %s\n", config.site_id,
	       config.room_id, config.device_id, iface,
	       config.gm_timeout_ms == 0 ? "this gateway" : "MQTT");
	fflush(stdout);

	while (!s_stop) {
		subscribe_if_needed();
		er_gateway_step(&s_gateway);
		if (run_seconds != 0 &&
		    osal_task_get_time_ms() - start >= run_seconds * 1000u) {
			break;
		}
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}

	mqtt_app_deinit();
	MongooseProcess_Deinit();
	er_gateway_deinit(&s_gateway);
	(void)hq_can_deinit(&can);
	return 0;
}
