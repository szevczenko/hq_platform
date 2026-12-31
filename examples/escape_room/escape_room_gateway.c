/* POSIX escape-room gateway: own entities plus CANopen child devices.
 *
 * Environment:
 *   ER_CAN_IFACE      CAN interface, default "vcan0"
 *   ER_MQTT_URL       broker, default "mqtt://127.0.0.1:1883"
 *   ER_SITE, ER_ROOM, ER_DEVICE_ID   ids, default "site1", "room1", "gw1"
 *   ER_RFID_UID       fixed hexadecimal tag; without it, read tags from stdin
 *   ER_GM_TIMEOUT_MS  forward the CAN game-master heartbeat only while the
 *                     MQTT controller heartbeat is this fresh, default 3000;
 *                     0: gateway is game master
 *   ER_HB_TIMEOUT_MS  own-entity controller heartbeat timeout, default 3000
 *   ER_STORAGE_IMAGE  stored parameters, default
 *                     /tmp/er_gateway_<device id>.littlefs
 *   ER_RUN_SECONDS    exit after this many seconds, 0: run until a signal
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_gateway.h"
#include "hq_can_gateway_table.h"

#include "er_device.h"
#include "er_gateway.h"
#include "er_gateway_defaults.h"
#include "er_rfid_fake_posix.h"
#include "hal_posix_can.h"
#include "hq_entity_mqtt.h"
#include "hq_storage.h"
#include "mongoose_process.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10u
#define FW_VERSION "0.1.0"

static volatile sig_atomic_t s_stop;
static hq_can_t s_can;
static er_device_t s_device;
static er_gateway_t s_gateway;
static er_rfid_fake_t s_rfid;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_GATEWAY_STORAGE_COUNT];

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "rfid", .rfid_driver = &er_rfid_fake_driver,
	  .rfid_context = &s_rfid },
	{ .entity_id = "in1", .pin = 10u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = 11u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "out1", .pin = 2u },
	{ .entity_id = "out2", .pin = 3u },
};

static bool gateway_state_members(struct cJSON *state, void *user)
{
	return er_gateway_add_state(user, state);
}

static void on_controller_heartbeat(uint32_t seq, void *user)
{
	er_device_on_controller_heartbeat(user, seq);
}

static int mqtt_start(hq_entity_t *dev, void *context)
{
	hq_integration_result_t result = hq_entity_mqtt_start(dev);

	if (result == HQ_INTEGRATION_OK) {
		result = hq_entity_mqtt_set_heartbeat_observer(
			dev, on_controller_heartbeat, context);
		if (result != HQ_INTEGRATION_OK) {
			hq_entity_mqtt_stop(dev);
		}
	}
	return result;
}

static int mqtt_step(hq_entity_t *dev, uint32_t now_ms, void *context)
{
	(void)context;
	return hq_entity_mqtt_step(dev, now_ms);
}

static void mqtt_stop(hq_entity_t *dev, void *context)
{
	(void)context;
	hq_entity_mqtt_stop(dev);
}

static const er_device_integration_t s_integration = {
	.context = &s_device,
	.start = mqtt_start,
	.step = mqtt_step,
	.stop = mqtt_stop,
};

static void on_signal(int sig)
{
	(void)sig;
	s_stop = 1;
}

static const char *env_or(const char *name, const char *fallback)
{
	const char *value = getenv(name);

	return value != NULL && value[0] != '\0' ? value : fallback;
}

static uint32_t env_uint(const char *name, uint32_t fallback)
{
	const char *value = getenv(name);

	return value != NULL && value[0] != '\0' ?
		       (uint32_t)strtoul(value, NULL, 10) : fallback;
}

int main(void)
{
	hq_integration_config_t integration_config = { 0 };
	er_device_config_t device_config = { 0 };
	er_gateway_config_t gateway_config = { 0 };
	hq_can_config_t can_config;
	const char *iface = env_or("ER_CAN_IFACE", "vcan0");
	const char *device_id = env_or("ER_DEVICE_ID", "gw1");
	uint32_t run_seconds = env_uint("ER_RUN_SECONDS", 0u);
	uint32_t started_at = osal_task_get_time_ms();
	bool can_initialized = false;
	bool mongoose_initialized = false;
	bool integration_initialized = false;
	bool device_initialized = false;
	bool gateway_initialized = false;
	int exit_code = 1;
	const char *image = env_or("ER_STORAGE_IMAGE", NULL);
	char default_image[96];

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (image == NULL) {
		(void)snprintf(default_image, sizeof(default_image),
			       "/tmp/er_gateway_%s.littlefs", device_id);
		image = default_image;
	}
	if (!er_device_storage_start(image, "/littlefs")) {
		fprintf(stderr, "[er-gateway] storage init failed (%s)\n", image);
		return 1;
	}
	if (hal_posix_can_bind(0u, iface) != HAL_OK) {
		fprintf(stderr, "[er-gateway] cannot bind CAN interface %s\n", iface);
		return 1;
	}
	hq_can_config_default(&can_config, 0u);
	if (hq_can_init(&s_can, &can_config) != HQ_CAN_OK) {
		fprintf(stderr, "[er-gateway] CAN init failed\n");
		return 1;
	}
	can_initialized = true;
	if (hq_can_start(&s_can) != HQ_CAN_OK) {
		fprintf(stderr, "[er-gateway] CAN start failed\n");
		goto cleanup;
	}

	integration_config.endpoint =
		env_or("ER_MQTT_URL", "mqtt://127.0.0.1:1883");
	integration_config.integration_id = device_id;
	integration_config.device_name = HQ_CONTRACT_ER_GATEWAY_NAME;
	integration_config.site_id = env_or("ER_SITE", "site1");
	integration_config.room_id = env_or("ER_ROOM", "room1");
	integration_config.device_type = HQ_CONTRACT_ER_GATEWAY_ID;
	integration_config.contract_rev = HQ_CONTRACT_ER_GATEWAY_REV;
	integration_config.fw_version = FW_VERSION;
	integration_config.meta_entities_json =
		HQ_CONTRACT_ER_GATEWAY_META_ENTITIES_JSON;
	MongooseProcess_Init();
	mongoose_initialized = true;
	if (hq_integration_init(&integration_config) != HQ_INTEGRATION_OK) {
		fprintf(stderr, "[er-gateway] integration init failed\n");
		goto cleanup;
	}
	integration_initialized = true;

	if (!er_rfid_fake_init(&s_rfid, STDIN_FILENO)) {
		fprintf(stderr, "[er-gateway] RFID fake init failed\n");
		goto cleanup;
	}
	device_config.contract = &hq_contract_er_gateway_entity_table;
	device_config.storage = s_storage;
	device_config.storage_capacity = sizeof(s_storage) / sizeof(s_storage[0]);
	device_config.channels = s_channels;
	device_config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	device_config.heartbeat_timeout_ms = env_uint("ER_HB_TIMEOUT_MS", 3000u);
	device_config.integration = &s_integration;
	device_config.storage_dir = "er_gateway";
	if (!er_device_init(&s_device, &device_config)) {
		fprintf(stderr, "[er-gateway] device init failed\n");
		goto cleanup;
	}
	device_initialized = true;

	gateway_config.can = &s_can;
	gateway_config.node_device_prefix = env_or("ER_NODE_PREFIX", "node");
	gateway_config.devices = hq_can_gateway_table;
	gateway_config.device_count = HQ_CAN_GATEWAY_TABLE_COUNT;
	gateway_config.entity_device = &s_device.dev;
	gateway_config.fw_version = FW_VERSION;
	gateway_config.gm_timeout_ms = env_uint(
		"ER_GM_TIMEOUT_MS", ER_GATEWAY_DEFAULT_GM_TIMEOUT_MS);
	if (!er_gateway_init(&s_gateway, &gateway_config)) {
		fprintf(stderr, "[er-gateway] CAN gateway init failed\n");
		goto cleanup;
	}
	gateway_initialized = true;
	if (hq_entity_mqtt_set_state_members(&s_device.dev,
					     gateway_state_members,
					     &s_gateway) != HQ_INTEGRATION_OK) {
		fprintf(stderr, "[er-gateway] state members failed\n");
		goto cleanup;
	}

	printf("[er-gateway] %s/%s on %s, game master: %s\n",
	       integration_config.site_id, device_id, iface,
	       gateway_config.gm_timeout_ms == 0u ? "this gateway" : "MQTT");
	if (gateway_config.gm_timeout_ms == 0u) {
		printf("[er-gateway] WARNING: gateway is the game master; losing "
		       "the controller does not end the game\n");
	}
	fflush(stdout);
	while (!s_stop) {
		(void)er_device_step(&s_device);
		er_gateway_step(&s_gateway);
		if (run_seconds != 0u &&
		    osal_task_get_time_ms() - started_at >= run_seconds * 1000u) {
			break;
		}
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}
	exit_code = 0;

cleanup:
	if (gateway_initialized) {
		er_gateway_deinit(&s_gateway);
	}
	if (device_initialized) {
		er_device_deinit(&s_device);
	}
	er_rfid_fake_deinit(&s_rfid);
	if (integration_initialized) {
		hq_integration_deinit();
	}
	if (can_initialized) {
		(void)hq_can_deinit(&s_can);
	}
	if (mongoose_initialized) {
		MongooseProcess_Deinit();
	}
	(void)hq_storage_deinit();
	return exit_code;
}
