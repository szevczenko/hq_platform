/* Contract-generated escape-room multi-I/O node on CANopen (POSIX reference).
 *
 * Environment:
 *   ER_CAN_IFACE      CAN interface, default "vcan0"
 *   ER_NODE_ID        CANopen node ID, 1..127 (default 1)
 *   ER_SERIAL_NUMBER  identity serial number, default the node ID
 *   ER_HB_TIMEOUT_MS  game-master heartbeat timeout while active, default 3000
 *   ER_STORAGE_IMAGE  stored parameters, default /tmp/er_node<node id>.littlefs
 *   ER_RUN_SECONDS    exit after this many seconds, 0: run until a signal
 */

#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define HQ_CONTRACT_ENTITY_TABLE
#include "hq_contract_er_multi_io.h"
#include "hq_contract_er_multi_io_canopen.h"

#include "er_device.h"
#include "hal_posix_can.h"
#include "hq_entity_canopen.h"
#include "hq_storage.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10u
#define GM_HEARTBEAT_ID (0x700u + 100u)

typedef struct {
	hq_entity_canopen_config_t adapter;
	atomic_bool heartbeat_pending;
} canopen_context_t;

static volatile sig_atomic_t s_stop;
static hq_can_t s_can;
static er_device_t s_device;
static canopen_context_t s_canopen;
static hq_can_consumer_t s_heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
static hq_entity_value_t
	s_storage[HQ_CONTRACT_ER_MULTI_IO_STORAGE_COUNT];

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

static void on_signal(int sig)
{
	(void)sig;
	s_stop = 1;
}

static unsigned env_uint(const char *name, unsigned fallback)
{
	const char *value = getenv(name);

	return value != NULL && value[0] != '\0' ?
		       (unsigned)strtoul(value, NULL, 10) :
		       fallback;
}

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

int main(void)
{
	const char *iface = getenv("ER_CAN_IFACE");
	unsigned node_id = env_uint("ER_NODE_ID",
				    HQ_CONTRACT_ER_MULTI_IO_CANOPEN_DEFAULT_NODE_ID);
	unsigned run_seconds = env_uint("ER_RUN_SECONDS", 0u);
	er_device_config_t device_config = { 0 };
	hq_can_config_t can_config;
	hal_can_filter_t heartbeat_filter = {
		.id = GM_HEARTBEAT_ID,
		.mask = 0x7ffu,
		.extended = false,
	};
	uint32_t started_at = osal_task_get_time_ms();

	const char *image = getenv("ER_STORAGE_IMAGE");
	char default_image[64];

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	atomic_init(&s_canopen.heartbeat_pending, false);
	if (iface == NULL || iface[0] == '\0') {
		iface = "vcan0";
	}
	if (node_id < 1u || node_id > 127u) {
		fprintf(stderr, "[er-node] ER_NODE_ID must be 1..127\n");
		return 1;
	}
	if (image == NULL || image[0] == '\0') {
		(void)snprintf(default_image, sizeof(default_image),
			       "/tmp/er_node%u.littlefs", node_id);
		image = default_image;
	}
	if (!er_device_storage_start(image, "/littlefs")) {
		fprintf(stderr, "[er-node] storage init failed (%s)\n", image);
		return 1;
	}
	if (hal_posix_can_bind(0u, iface) != HAL_OK) {
		fprintf(stderr, "[er-node] cannot bind CAN interface %s\n", iface);
		return 1;
	}
	hq_can_config_default(&can_config, 0u);
	can_config.rx_poll_ms = 1u;
	if (hq_can_init(&s_can, &can_config) != HQ_CAN_OK ||
	    hq_can_start(&s_can) != HQ_CAN_OK) {
		fprintf(stderr, "[er-node] CAN start failed\n");
		(void)hq_can_deinit(&s_can);
		return 1;
	}
	if (hq_can_subscribe(&s_can, &heartbeat_filter, on_heartbeat_frame,
			     &s_canopen, &s_heartbeat_consumer) != HQ_CAN_OK) {
		fprintf(stderr, "[er-node] heartbeat subscription failed\n");
		(void)hq_can_deinit(&s_can);
		return 1;
	}

	s_canopen.adapter.can = &s_can;
	s_canopen.adapter.node_id = (uint8_t)node_id;
	s_canopen.adapter.vendor_id = HQ_CONTRACT_ER_MULTI_IO_CANOPEN_VENDOR_ID;
	s_canopen.adapter.product_code =
		HQ_CONTRACT_ER_MULTI_IO_CANOPEN_PRODUCT_CODE;
	s_canopen.adapter.contract_rev = HQ_CONTRACT_ER_MULTI_IO_REV_U32;
	s_canopen.adapter.serial_number = env_uint("ER_SERIAL_NUMBER", node_id);
	device_config.contract = &hq_contract_er_multi_io_entity_table;
	device_config.storage = s_storage;
	device_config.storage_capacity = sizeof(s_storage) / sizeof(s_storage[0]);
	device_config.channels = s_channels;
	device_config.channel_count = sizeof(s_channels) / sizeof(s_channels[0]);
	device_config.heartbeat_timeout_ms = env_uint("ER_HB_TIMEOUT_MS", 3000u);
	device_config.integration = &s_integration;
	device_config.storage_dir = "er_node";
	if (!er_device_init(&s_device, &device_config)) {
		fprintf(stderr, "[er-node] device init failed\n");
		(void)hq_can_unsubscribe(&s_can, s_heartbeat_consumer);
		(void)hq_can_deinit(&s_can);
		return 1;
	}

	printf("[er-node] multi-I/O node %u on %s, heartbeat timeout %u ms\n",
	       node_id, iface, (unsigned)device_config.heartbeat_timeout_ms);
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
	(void)hq_can_unsubscribe(&s_can, s_heartbeat_consumer);
	(void)hq_can_deinit(&s_can);
	(void)hq_storage_deinit();
	return 0;
}
