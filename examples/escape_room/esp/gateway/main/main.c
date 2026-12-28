#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hq_config.h"
#include "sdkconfig.h"

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_gateway.h"
#include "hq_can_gateway_table.h"

#include "er_device.h"
#include "er_gateway.h"
#include "hq_cmd.h"
#include "hq_entity_mqtt.h"
#include "hq_net_wifi.h"
#include "mongoose_process.h"
#include "mqtt_config.h"
#include "osal_mount.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10u
/* Below the CAN receive task, which feeds the gateway's queues. */
#define GATEWAY_TASK_PRIORITY 4u
#define CONFIG_POLL_PERIOD_MS 100u
#define FW_VERSION "0.1.0"
#define STORAGE_DEVICE "storage"
#define STORAGE_MOUNT "/littlefs"

static hq_can_t s_can;
static er_device_t s_device;
static er_gateway_t s_gateway;
static char s_device_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_GATEWAY_STATE_COUNT +
		  HQ_CONTRACT_ER_GATEWAY_PARAMETER_COUNT];

static bool rfid_poll(void *context, uint8_t *uid, size_t *len)
{
	(void)context;
	(void)uid;
	if (len != NULL) {
		*len = 0u;
	}
	return false;
}

/* No chip-specific RFID driver belongs to the platform. Products replace this
 * absent-card stub with their reader driver; the contract entity stays
 * attached. */
static const hq_rfid_driver_t s_rfid_driver = {
	.poll = rfid_poll,
};

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "rfid", .rfid_driver = &s_rfid_driver },
	{ .entity_id = "in1", .pin = CONFIG_ER_GATEWAY_IN1_GPIO,
	  .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = CONFIG_ER_GATEWAY_IN2_GPIO,
	  .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "out1", .pin = CONFIG_ER_GATEWAY_OUT1_GPIO },
	{ .entity_id = "out2", .pin = CONFIG_ER_GATEWAY_OUT2_GPIO },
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

static void on_network_event(void *context)
{
	(void)context;
}

static bool storage_start(void)
{
	if (osal_mount(STORAGE_DEVICE, STORAGE_MOUNT) == OSAL_SUCCESS) {
		return true;
	}

	printf("er-gateway: mounting storage failed; formatting it\n");
	if (osal_mkfs(NULL, STORAGE_DEVICE, STORAGE_MOUNT, 0u, 0u) !=
	    OSAL_SUCCESS) {
		return false;
	}
	return osal_mount(STORAGE_DEVICE, STORAGE_MOUNT) == OSAL_SUCCESS;
}

static bool make_device_id(void)
{
	uint8_t mac[6];
	esp_err_t mac_result = esp_efuse_mac_get_default(mac);
	int written;

	if (mac_result != ESP_OK) {
		printf("er-gateway: cannot read base MAC (%d)\n", (int)mac_result);
		return false;
	}
	written = snprintf(s_device_id, sizeof(s_device_id),
			   "%s-%02x%02x%02x%02x%02x%02x",
			   CONFIG_ER_GATEWAY_DEVICE_PREFIX,
			   (unsigned)mac[0], (unsigned)mac[1],
			   (unsigned)mac[2], (unsigned)mac[3],
			   (unsigned)mac[4], (unsigned)mac[5]);
	if (written < 0 || (size_t)written >= sizeof(s_device_id)) {
		printf("er-gateway: device ID prefix is too long\n");
		return false;
	}
	return true;
}

static void wait_for_network(void)
{
	bool reported = false;

	while (!hq_net_is_connected()) {
		if (!reported) {
			printf("er-gateway: waiting for Wi-Fi; stored credentials "
			       "are used automatically, or run: wifi --connect "
			       "<ssid> --password <pass>\n");
			reported = true;
		}
		(void)osal_task_delay_ms(CONFIG_POLL_PERIOD_MS);
	}
}

static void wait_for_broker(void)
{
	bool reported = false;

	for (;;) {
		const char *endpoint =
			mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS);
		const char *username =
			mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME);

		if (endpoint[0] != '\0' &&
		    (username[0] == '\0' || strcmp(username, s_device_id) == 0)) {
			return;
		}
		if (!reported) {
			printf("er-gateway: waiting for mqtt.json; run: mqtt "
			       "--set-address <url>, mqtt --set-user %s, mqtt "
			       "--set-pass <pass>, mqtt --save\n",
			       s_device_id);
			reported = true;
		}
		(void)osal_task_delay_ms(CONFIG_POLL_PERIOD_MS);
	}
}

static void gateway_run(void)
{
	hq_net_wifi_config_t wifi_config = {
		.startup_mode = HQ_NET_WIFI_STARTUP_MODE_STATION_ONLY,
	};
	hq_net_config_t net_config = {
		.backend = HQ_NET_BACKEND_WIFI,
		.backend_config = &wifi_config,
	};
	hq_net_callbacks_t net_callbacks = {
		.on_connected = on_network_event,
		.on_disconnected = on_network_event,
	};
	hq_integration_config_t integration_config = { 0 };
	er_device_config_t device_config = { 0 };
	er_gateway_config_t gateway_config = { 0 };
	hq_can_config_t can_config;
	bool can_initialized = false;
	bool network_started = false;
	bool mongoose_started = false;
	bool integration_started = false;
	bool device_initialized = false;
	bool gateway_initialized = false;

	if (!storage_start()) {
		printf("er-gateway: storage init failed\n");
		return;
	}

	/* Initialize before the CLI so its mqtt setters update the loaded file. */
	mqtt_config_init();
	if (hq_cmd_init() != 0) {
		printf("er-gateway: CLI init failed\n");
		(void)osal_unmount(STORAGE_MOUNT);
		return;
	}
	if (!make_device_id()) {
		goto out;
	}

	hq_can_config_default(&can_config, 0u);
	can_config.rx_poll_ms = 1u;
	if (hq_can_init(&s_can, &can_config) != HQ_CAN_OK) {
		printf("er-gateway: CAN init failed\n");
		goto out;
	}
	can_initialized = true;
	if (hq_can_start(&s_can) != HQ_CAN_OK) {
		printf("er-gateway: CAN start failed\n");
		goto out;
	}

	/* Station-only startup loads wifi_ap.json through Wi-Fi management. */
	if (hq_net_start(&net_config, &net_callbacks) != HQ_NET_OK) {
		printf("er-gateway: Wi-Fi start failed\n");
		goto out;
	}
	network_started = true;
	wait_for_network();
	wait_for_broker();

	MongooseProcess_Init();
	if (!MongooseProcess_IsRunning()) {
		printf("er-gateway: Mongoose start failed\n");
		goto out;
	}
	mongoose_started = true;

	integration_config.endpoint =
		mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS);
	integration_config.integration_id = s_device_id;
	integration_config.credential =
		mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD);
	integration_config.device_name = HQ_CONTRACT_ER_GATEWAY_NAME;
	integration_config.site_id = CONFIG_ER_GATEWAY_SITE_ID;
	integration_config.room_id = CONFIG_ER_GATEWAY_ROOM_ID;
	integration_config.device_type = HQ_CONTRACT_ER_GATEWAY_ID;
	integration_config.contract_rev = HQ_CONTRACT_ER_GATEWAY_REV;
	integration_config.fw_version = FW_VERSION;
	integration_config.meta_entities_json =
		HQ_CONTRACT_ER_GATEWAY_META_ENTITIES_JSON;
	if (hq_integration_init(&integration_config) != HQ_INTEGRATION_OK) {
		printf("er-gateway: integration init failed\n");
		goto out;
	}
	integration_started = true;

	device_config.contract = &hq_contract_er_gateway_entity_table;
	device_config.storage = s_storage;
	device_config.storage_capacity = sizeof(s_storage) / sizeof(s_storage[0]);
	device_config.channels = s_channels;
	device_config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	device_config.heartbeat_timeout_ms =
		CONFIG_ER_GATEWAY_HEARTBEAT_TIMEOUT_MS;
	device_config.integration = &s_integration;
	if (!er_device_init(&s_device, &device_config)) {
		printf("er-gateway: device init failed\n");
		goto out;
	}
	device_initialized = true;

	gateway_config.can = &s_can;
	gateway_config.node_device_prefix = CONFIG_ER_GATEWAY_NODE_DEVICE_PREFIX;
	gateway_config.devices = hq_can_gateway_table;
	gateway_config.device_count = HQ_CAN_GATEWAY_TABLE_COUNT;
	gateway_config.entity_device = &s_device.dev;
	gateway_config.fw_version = FW_VERSION;
	gateway_config.gm_timeout_ms = CONFIG_ER_GATEWAY_GM_TIMEOUT_MS;
	if (!er_gateway_init(&s_gateway, &gateway_config)) {
		printf("er-gateway: CAN gateway init failed\n");
		goto out;
	}
	gateway_initialized = true;
	if (hq_entity_mqtt_set_state_members(&s_device.dev,
					     gateway_state_members,
					     &s_gateway) != HQ_INTEGRATION_OK) {
		printf("er-gateway: state members failed\n");
		goto out;
	}

	printf("er-gateway: %s on %s, site=%s room=%s, TWAI TX=GPIO%d RX=GPIO%d\n",
	       s_device_id, integration_config.endpoint,
	       integration_config.site_id, integration_config.room_id,
	       CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO, CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO);
	printf("er-gateway: game master: %s; RFID uses the absent-card stub\n",
	       gateway_config.gm_timeout_ms == 0u ? "this gateway" : "MQTT");
	for (;;) {
		(void)er_device_step(&s_device);
		(void)er_gateway_step(&s_gateway);
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}

out:
	if (gateway_initialized) {
		er_gateway_deinit(&s_gateway);
	}
	if (device_initialized) {
		er_device_deinit(&s_device);
	}
	if (integration_started) {
		hq_integration_deinit();
	}
	if (mongoose_started) {
		MongooseProcess_Deinit();
	}
	if (network_started) {
		hq_net_stop();
	}
	if (can_initialized) {
		(void)hq_can_deinit(&s_can);
	}
	hq_cmd_deinit();
	(void)osal_unmount(STORAGE_MOUNT);
}

static void gateway_task(void *arg)
{
	(void)arg;
	gateway_run();
	vTaskDelete(NULL);
}

void app_main(void)
{
	static osal_task_id_t task;

	if (osal_task_create(&task, "er_gateway", gateway_task, NULL, NULL,
			     CONFIG_ER_GATEWAY_TASK_STACK_SIZE,
			     GATEWAY_TASK_PRIORITY, NULL) != OSAL_SUCCESS) {
		printf("er-gateway: task creation failed\n");
	}
}
