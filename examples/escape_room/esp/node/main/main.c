#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_mac.h"
#include "hq_config.h"
#include "sdkconfig.h"

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"
#include "hq_contract_er_multi_io_canopen.h"

#include "er_device.h"
#include "hq_entity_canopen.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10u
#define GM_HEARTBEAT_ID (0x700u + 100u)

typedef struct {
	hq_entity_canopen_config_t adapter;
	atomic_bool heartbeat_pending;
} canopen_context_t;

static hq_can_t s_can;
static er_device_t s_device;
static canopen_context_t s_canopen;
static hq_can_consumer_t s_heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_MULTI_IO_STATE_COUNT +
		  HQ_CONTRACT_ER_MULTI_IO_PARAMETER_COUNT];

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
	s_canopen.adapter.node_id = HQ_CONTRACT_ER_MULTI_IO_CANOPEN_NODE_ID;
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
	if (!er_device_init(&s_device, &device_config)) {
		printf("er-node: device init failed\n");
		(void)hq_can_unsubscribe(&s_can, s_heartbeat_consumer);
		(void)hq_can_deinit(&s_can);
		return;
	}

	printf("er-node: node %u, serial %08X, TWAI TX=GPIO%d RX=GPIO%d\n",
	       (unsigned)HQ_CONTRACT_ER_MULTI_IO_CANOPEN_NODE_ID, (unsigned)serial,
	       CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO, CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO);
	for (;;) {
		(void)er_device_step(&s_device);
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}
}
