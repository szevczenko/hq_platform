/* Direct MQTT escape-room multi-I/O node (POSIX reference).
 *
 * Environment:
 *   ER_MQTT_URL       broker, default "mqtt://127.0.0.1:1883"
 *   ER_SITE, ER_ROOM, ER_DEVICE_ID  topic ids, default site1/room1/multi_io1
 *   ER_HB_TIMEOUT_MS  controller heartbeat timeout while active, default 3000
 *   ER_STORAGE_IMAGE  stored parameters, default
 *                     /tmp/er_mqtt_<device id>.littlefs
 *   ER_RUN_SECONDS    exit after this many seconds, 0: run until a signal
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"

#include "er_device.h"
#include "hq_entity_mqtt.h"
#include "hq_storage.h"
#include "mongoose_process.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10u

static volatile sig_atomic_t s_stop;
static er_device_t s_device;
static hq_entity_value_t s_storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT];

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "out1", .pin = 2u },
	{ .entity_id = "out2", .pin = 3u },
	{ .entity_id = "out3", .pin = 4u },
	{ .entity_id = "out4", .pin = 5u },
	{ .entity_id = "in1", .pin = 10u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = 11u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in3", .pin = 12u, .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in4", .pin = 13u, .pull = HAL_GPIO_PULL_DOWN },
};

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

int main(void)
{
	hq_integration_config_t integration_config;
	er_device_config_t device_config;
	hq_integration_result_t integration_result;
	const char *device_id = env_or("ER_DEVICE_ID", "multi_io1");
	unsigned run_seconds =
		(unsigned)strtoul(env_or("ER_RUN_SECONDS", "0"), NULL, 10);
	uint32_t started_at = osal_task_get_time_ms();

	const char *image = env_or("ER_STORAGE_IMAGE", NULL);
	char default_image[96];

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	memset(&integration_config, 0, sizeof(integration_config));
	integration_config.endpoint =
		env_or("ER_MQTT_URL", "mqtt://127.0.0.1:1883");
	integration_config.integration_id = device_id;
	integration_config.device_name = HQ_CONTRACT_ER_MULTI_IO_NAME;
	integration_config.site_id = env_or("ER_SITE", "site1");
	integration_config.room_id = env_or("ER_ROOM", "room1");
	integration_config.device_type = HQ_CONTRACT_ER_MULTI_IO_ID;
	integration_config.contract_rev = HQ_CONTRACT_ER_MULTI_IO_REV;
	integration_config.fw_version = "0.1.0";
	integration_config.meta_entities_json =
		HQ_CONTRACT_ER_MULTI_IO_META_ENTITIES_JSON;

	memset(&device_config, 0, sizeof(device_config));
	device_config.contract = &hq_contract_er_multi_io_entity_table;
	device_config.storage = s_storage;
	device_config.storage_capacity =
		sizeof(s_storage) / sizeof(s_storage[0]);
	device_config.channels = s_channels;
	device_config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	device_config.heartbeat_timeout_ms =
		(uint32_t)strtoul(env_or("ER_HB_TIMEOUT_MS", "3000"), NULL, 10);
	device_config.integration = &s_integration;

	device_config.storage_dir = "er_node";
	if (image == NULL) {
		(void)snprintf(default_image, sizeof(default_image),
			       "/tmp/er_mqtt_%s.littlefs", device_id);
		image = default_image;
	}
	if (!er_device_storage_start(image, "/littlefs")) {
		fprintf(stderr, "[er-mqtt-node] storage init failed (%s)\n",
			image);
		return 1;
	}

	MongooseProcess_Init();
	integration_result = hq_integration_init(&integration_config);
	if (integration_result != HQ_INTEGRATION_OK) {
		fprintf(stderr, "[er-mqtt-node] integration init failed (%d)\n",
			(int)integration_result);
		MongooseProcess_Deinit();
		return 1;
	}
	if (!er_device_init(&s_device, &device_config)) {
		fprintf(stderr, "[er-mqtt-node] device init failed\n");
		hq_integration_deinit();
		MongooseProcess_Deinit();
		return 1;
	}

	printf("[er-mqtt-node] %s/%s/%s on %s, heartbeat timeout %u ms\n",
	       integration_config.site_id, integration_config.room_id, device_id,
	       integration_config.endpoint, device_config.heartbeat_timeout_ms);
	fflush(stdout);
	while (!s_stop) {
		(void)er_device_step(&s_device);
		if (run_seconds != 0u &&
		    osal_task_get_time_ms() - started_at >= run_seconds * 1000u) {
			break;
		}
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}

	er_device_deinit(&s_device);
	hq_integration_deinit();
	MongooseProcess_Deinit();
	(void)hq_storage_deinit();
	return 0;
}
