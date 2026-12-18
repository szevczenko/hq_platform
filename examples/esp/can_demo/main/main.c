/*
 * can_demo: smallest useful node on a CAN bus.
 *
 *   - starts hq_can on controller 0 (TWAI, 500 kbit/s),
 *   - sends a heartbeat every second: id 0x7F0, 4-byte big-endian counter,
 *   - answers every frame with id 0x100 by id 0x101 and the same data
 *     (try: cansend can0 100#DEADBEEF  ->  candump shows 101#DEADBEEF),
 *   - prints every received frame, and the bus state every 5 s,
 *   - runs the hq_cmd CLI: `can status`, `can send 0 123 11 22`, `can dump 0`.
 */

#include <stdio.h>

#include "hq_can.h"
#include "hq_cmd.h"
#include "osal_task.h"

#define HEARTBEAT_ID 0x7F0u
#define ECHO_REQUEST_ID 0x100u
#define ECHO_REPLY_ID 0x101u

static hq_can_t s_can;

static void on_frame(hq_can_t *can, const hal_can_frame_t *f, void *user)
{
	unsigned i;

	(void)user;
	printf("rx %s %03X%s [%u]", f->extended ? "ext" : "std",
	       (unsigned)f->id, f->remote ? " RTR" : "", (unsigned)f->len);
	for (i = 0; i < f->len && !f->remote; i++)
		printf(" %02X", (unsigned)f->data[i]);
	printf("\n");

	if (!f->extended && !f->remote && f->id == ECHO_REQUEST_ID) {
		hal_can_frame_t reply = *f;

		reply.id = ECHO_REPLY_ID;
		(void)hq_can_send(can, &reply, 20);
	}
}

static void on_health(hq_can_t *can, hq_can_health_t from, hq_can_health_t to,
		      void *user)
{
	(void)can;
	(void)user;
	printf("can health: %s -> %s\n", hq_can_health_name(from),
	       hq_can_health_name(to));
}

void app_main(void)
{
	hal_can_filter_t any_std = { .id = 0, .mask = 0, .extended = false };
	hal_can_filter_t any_ext = { .id = 0, .mask = 0, .extended = true };
	hq_can_config_t config;
	uint32_t counter = 0;
	hq_can_result_t rc;

	printf("\ncan_demo: TWAI TX=GPIO%d RX=GPIO%d, 500 kbit/s\n",
	       CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO, CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO);

	hq_can_config_default(&config, 0);
	config.on_health = on_health;
#if CONFIG_CAN_DEMO_LOOPBACK
	/* Bench test: own frames are received back, no partner has to ACK. */
	config.hal.mode = HAL_CAN_MODE_LOOPBACK;
	printf("can_demo: LOOPBACK mode (own frames come back)\n");
#endif

	rc = hq_can_init(&s_can, &config);
	if (rc == HQ_CAN_OK)
		rc = hq_can_subscribe(&s_can, &any_std, on_frame, NULL, NULL);
	if (rc == HQ_CAN_OK)
		rc = hq_can_subscribe(&s_can, &any_ext, on_frame, NULL, NULL);
	if (rc == HQ_CAN_OK)
		rc = hq_can_start(&s_can);
	if (rc != HQ_CAN_OK) {
		printf("can_demo: CAN start failed (%d)\n", (int)rc);
		return;
	}
	printf("can_demo: CAN started\n");

	if (hq_cmd_init() == 0)
		hq_cmd_process();

	for (;;) {
		hal_can_frame_t hb = { .id = HEARTBEAT_ID, .len = 4 };
		hq_can_info_t info;
		hq_can_result_t sent;

		hb.data[0] = (uint8_t)(counter >> 24);
		hb.data[1] = (uint8_t)(counter >> 16);
		hb.data[2] = (uint8_t)(counter >> 8);
		hb.data[3] = (uint8_t)counter;
		sent = hq_can_send(&s_can, &hb, 0);
		counter++;

		if (counter % 5u == 0u && hq_can_get_info(&s_can, &info) == HQ_CAN_OK)
			printf("can: health=%s tec=%u rec=%u tx=%u (last send %d) rx=%u pending=%u failed=%u\n",
			       hq_can_health_name(info.health),
			       (unsigned)info.hal.tx_error_counter,
			       (unsigned)info.hal.rx_error_counter,
			       (unsigned)info.tx_frames, (int)sent,
			       (unsigned)info.rx_frames,
			       (unsigned)info.hal.tx_pending,
			       (unsigned)info.hal.tx_failed_count);
		(void)osal_task_delay_ms(1000u);
	}
}
