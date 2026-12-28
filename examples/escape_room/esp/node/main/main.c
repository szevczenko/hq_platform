#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "hq_config.h"
#include "sdkconfig.h"

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"
#include "hq_contract_er_multi_io_canopen.h"

#include "er_device.h"
#include "hq_cmd.h"
#include "hq_entity_canopen.h"
#include "hq_storage.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10u
#define GM_HEARTBEAT_ID (0x700u + 100u)
#define NODE_ID_MIN 1u
#define NODE_ID_MAX 31u
#define NVS_NAMESPACE "er_node"
#define NVS_KEY_NODE_ID "node_id"
#define STORAGE_DEVICE "storage"
#define STORAGE_MOUNT "/littlefs"

typedef struct {
	hq_entity_canopen_config_t adapter;
	atomic_bool heartbeat_pending;
} canopen_context_t;

static hq_can_t s_can;
static er_device_t s_device;
static uint8_t s_node_id = CONFIG_ER_NODE_ID;
static canopen_context_t s_canopen;
static hq_can_consumer_t s_heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT];

static const er_device_channel_t s_channels[] = {
	{ .entity_id = "out1", .pin = CONFIG_ER_NODE_OUT1_GPIO },
	{ .entity_id = "out2", .pin = CONFIG_ER_NODE_OUT2_GPIO },
	{ .entity_id = "out3", .pin = CONFIG_ER_NODE_OUT3_GPIO },
	{ .entity_id = "out4", .pin = CONFIG_ER_NODE_OUT4_GPIO },
	{ .entity_id = "in1", .pin = CONFIG_ER_NODE_IN1_GPIO,
	  .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in2", .pin = CONFIG_ER_NODE_IN2_GPIO,
	  .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in3", .pin = CONFIG_ER_NODE_IN3_GPIO,
	  .pull = HAL_GPIO_PULL_DOWN },
	{ .entity_id = "in4", .pin = CONFIG_ER_NODE_IN4_GPIO,
	  .pull = HAL_GPIO_PULL_DOWN },
};

static int canopen_start(hq_entity_t *dev, void *context)
{
	canopen_context_t *canopen = context;

	return hq_entity_canopen_start(dev, &canopen->adapter);
}

static int canopen_step(hq_entity_t *dev, uint32_t now_ms, void *context)
{
	(void)context;
	return hq_entity_canopen_step(dev, now_ms);
}

static void canopen_stop(hq_entity_t *dev, void *context)
{
	(void)context;
	hq_entity_canopen_stop(dev);
}

static bool take_heartbeat(void *context)
{
	canopen_context_t *canopen = context;

	return atomic_exchange(&canopen->heartbeat_pending, false);
}

static const er_device_integration_t s_integration = {
	.context = &s_canopen,
	.start = canopen_start,
	.step = canopen_step,
	.stop = canopen_stop,
	.take_heartbeat = take_heartbeat,
};

static void on_heartbeat_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user)
{
	canopen_context_t *canopen = user;

	(void)can;
	if (!frame->extended && !frame->remote && frame->id == GM_HEARTBEAT_ID &&
	    frame->len >= 1u) {
		atomic_store(&canopen->heartbeat_pending, true);
	}
}

static bool node_id_valid(unsigned int id)
{
	return id >= NODE_ID_MIN && id <= NODE_ID_MAX;
}

static bool nvs_ready(void)
{
	esp_err_t err = nvs_flash_init();

	if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
	    err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
		err = nvs_flash_erase();
		if (err == ESP_OK) {
			err = nvs_flash_init();
		}
	}
	return err == ESP_OK;
}

/* Stored node ID, or the Kconfig default when none (or an invalid one) is stored. */
static uint8_t load_node_id(void)
{
	uint8_t id = 0u;
	nvs_handle_t handle;

	if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
		if (nvs_get_u8(handle, NVS_KEY_NODE_ID, &id) != ESP_OK) {
			id = 0u;
		}
		nvs_close(handle);
	}
	return node_id_valid(id) ? id : (uint8_t)CONFIG_ER_NODE_ID;
}

static bool store_node_id(uint8_t id)
{
	nvs_handle_t handle;
	bool stored;

	if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
		return false;
	}
	stored = nvs_set_u8(handle, NVS_KEY_NODE_ID, id) == ESP_OK &&
		 nvs_commit(handle) == ESP_OK;
	nvs_close(handle);
	return stored;
}

static void node_id_command(hq_cmd_cli_t *cli, char *args, void *context)
{
	const char *text;
	char *end = NULL;
	unsigned long id;

	(void)cli;
	(void)context;
	if (args != NULL) {
		hq_cmd_tokenize_args(args);
	}
	text = args != NULL ? hq_cmd_get_token(args, 1u) : NULL;
	if (text == NULL) {
		printf("node-id: stored/default %u (applies after restart)\n",
		       (unsigned)load_node_id());
		return;
	}
	id = strtoul(text, &end, 10);
	if (*end != '\0' || !node_id_valid((unsigned int)id)) {
		printf("node-id: usage node-id [%u..%u]\n", NODE_ID_MIN, NODE_ID_MAX);
		return;
	}
	if (!store_node_id((uint8_t)id)) {
		printf("node-id: cannot store the value\n");
		return;
	}
	printf("node-id: stored %lu, restart the node to apply\n", id);
}

static uint32_t base_mac_serial(const uint8_t mac[6])
{
	/* CANopen identity has a 32-bit serial; use the base MAC's low four octets. */
	return ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) |
	       ((uint32_t)mac[4] << 8) | (uint32_t)mac[5];
}

void app_main(void)
{
	uint8_t mac[6];
	uint32_t serial;
	er_device_config_t device_config = { 0 };
	hq_can_config_t can_config;
	hal_can_filter_t heartbeat_filter = {
		.id = GM_HEARTBEAT_ID,
		.mask = 0x7ffu,
		.extended = false,
	};
	esp_err_t mac_result = esp_efuse_mac_get_default(mac);

	if (mac_result != ESP_OK) {
		printf("er-node: cannot read base MAC (%d)\n", (int)mac_result);
		return;
	}
	serial = base_mac_serial(mac);
	if (!nvs_ready()) {
		printf("er-node: NVS not available, using default node ID\n");
	}
	s_node_id = load_node_id();
	if (!er_device_storage_start(STORAGE_DEVICE, STORAGE_MOUNT)) {
		printf("er-node: storage init failed\n");
		return;
	}
	atomic_init(&s_canopen.heartbeat_pending, false);

	hq_can_config_default(&can_config, 0u);
	can_config.rx_poll_ms = 1u;
	if (hq_can_init(&s_can, &can_config) != HQ_CAN_OK ||
	    hq_can_start(&s_can) != HQ_CAN_OK) {
		printf("er-node: CAN start failed\n");
		(void)hq_can_deinit(&s_can);
		return;
	}
	if (hq_can_subscribe(&s_can, &heartbeat_filter, on_heartbeat_frame,
			     &s_canopen, &s_heartbeat_consumer) != HQ_CAN_OK) {
		printf("er-node: heartbeat subscription failed\n");
		(void)hq_can_deinit(&s_can);
		return;
	}

	s_canopen.adapter.can = &s_can;
	s_canopen.adapter.node_id = s_node_id;
	s_canopen.adapter.vendor_id = HQ_CONTRACT_ER_MULTI_IO_CANOPEN_VENDOR_ID;
	s_canopen.adapter.product_code =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PRODUCT_CODE;
	s_canopen.adapter.contract_rev =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_CONTRACT_REV;
	s_canopen.adapter.serial_number = serial;

	device_config.contract = &hq_contract_er_multi_io_entity_table;
	device_config.storage = s_storage;
	device_config.storage_capacity = sizeof(s_storage) / sizeof(s_storage[0]);
	device_config.channels = s_channels;
	device_config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	device_config.heartbeat_timeout_ms = CONFIG_ER_NODE_HEARTBEAT_TIMEOUT_MS;
	device_config.integration = &s_integration;
	device_config.storage_dir = "er_node";
	if (!er_device_init(&s_device, &device_config)) {
		printf("er-node: device init failed\n");
		(void)hq_can_unsubscribe(&s_can, s_heartbeat_consumer);
		(void)hq_can_deinit(&s_can);
		return;
	}

	printf("er-node: node %u, serial %08X, TWAI TX=GPIO%d RX=GPIO%d\n",
	       (unsigned)s_node_id, (unsigned)serial,
	       CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO, CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO);
	if (hq_cmd_init() == 0) {
		const hq_cmd_binding_t binding = {
			.name = "node-id",
			.help = "Show or store the CANopen node ID: node-id [1..31]",
			.tokenize_args = false,
			.context = NULL,
			.handler = node_id_command,
		};

		(void)hq_cmd_register(&binding);
		hq_cmd_process();
	}
	for (;;) {
		(void)er_device_step(&s_device);
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}
}
