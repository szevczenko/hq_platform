/*
 * CAN HAL on the ESP-IDF TWAI backend, against a driver test double
 *
 * Compiles the real dispatcher (src/hal/hq_hal/esp/hal_can_esp.c) and TWAI
 * backend (hal_can_twai.c) on the host. The esp_driver_twai node API is
 * replaced by tests/hal_esp/twai_mock.c, the OSAL queue and mutex by
 * osal_mock.c. The same contract as hal_can_test.c is checked, plus what is
 * specific to this backend:
 *
 *   - how hal_can_config_t is translated into the driver configuration
 *     (pins, bitrate, modes, queue depth, retry limit),
 *   - the transmit pool: the driver queues a pointer, so a frame must stay
 *     intact until it is on the bus,
 *   - the ISR to queue bridge, overflow accounting and software filters,
 *   - error mapping and failure-atomic init,
 *   - deinit while a task is blocked in hal_can_receive().
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "hal_can.h"
#include "twai_mock.h"
#include "unity.h"

static hal_can_config_t config(hal_can_mode_t mode)
{
	hal_can_config_t c;

	memset(&c, 0, sizeof(c));
	c.bitrate = 500000u;
	c.mode = mode;
	return c;
}

static hal_can_frame_t frame(uint32_t id, bool ext, uint8_t len, uint8_t fill)
{
	hal_can_frame_t f;

	memset(&f, 0, sizeof(f));
	f.id = id;
	f.extended = ext;
	f.len = len;
	memset(f.data, fill, len);
	return f;
}

static void sleep_ms(unsigned ms)
{
	struct timespec ts = { .tv_sec = ms / 1000u,
			       .tv_nsec = (long)(ms % 1000u) * 1000000L };

	nanosleep(&ts, NULL);
}

static uint32_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void open_default(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
}

void setUp(void)
{
	twai_mock_reset();
}

void tearDown(void)
{
	(void)hal_can_deinit(0);
	(void)hal_can_deinit(1);
}

/* ---- init / deinit ---------------------------------------------------- */

void test_init_validates_arguments(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(0, NULL));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_can_init(HAL_CAN_MAX_CONTROLLERS, &c));
	c.bitrate = 0;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(0, &c));
	c = config((hal_can_mode_t)9);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(0, &c));
	c = config(HAL_CAN_MODE_NORMAL);
	c.tx_queue_len = 5000;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(0, twai_mock_nodes_alive());
}

void test_second_controller_is_reserved_for_an_external_backend(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_SUPPORTED, hal_can_init(1, &c));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_deinit(1));
}

void test_calls_before_init_and_double_init(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	hal_can_frame_t f = frame(1, false, 0, 0);
	hal_can_status_t st;

	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_receive(0, &f, 0));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_recover(0));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_set_filters(0, NULL, 0));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_deinit(0));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_ALREADY_INITIALIZED, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(1, twai_mock_nodes_alive());
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(0));
	TEST_ASSERT_EQUAL_INT(0, twai_mock_nodes_alive());
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
}

void test_init_configures_the_driver(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	const twai_onchip_node_config_t *n;

	c.bitrate = 250000u;
	c.tx_queue_len = 7;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	n = twai_mock_config();
	TEST_ASSERT_EQUAL_INT(17, n->io_cfg.tx);
	TEST_ASSERT_EQUAL_INT(18, n->io_cfg.rx);
	TEST_ASSERT_EQUAL_INT(-1, n->io_cfg.quanta_clk_out);
	TEST_ASSERT_EQUAL_INT(-1, n->io_cfg.bus_off_indicator);
	TEST_ASSERT_EQUAL_UINT32(250000u, n->bit_timing.bitrate);
	TEST_ASSERT_EQUAL_UINT32(7, n->tx_queue_depth);
	TEST_ASSERT_TRUE(n->fail_retry_cnt >= 0); /* bounded: no wedged queue */
	TEST_ASSERT_EQUAL_UINT32(0, n->flags.enable_listen_only);
	TEST_ASSERT_EQUAL_UINT32(0, n->flags.enable_loopback);
	TEST_ASSERT_TRUE(twai_mock_callbacks_registered());
	TEST_ASSERT_TRUE(twai_mock_enabled());

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(0));
	TEST_ASSERT_FALSE(twai_mock_enabled());
}

void test_default_queue_depth_and_modes(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_LISTEN_ONLY);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_TRUE(twai_mock_config()->tx_queue_depth > 0u);
	TEST_ASSERT_EQUAL_UINT32(1, twai_mock_config()->flags.enable_listen_only);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(0));

	c = config(HAL_CAN_MODE_LOOPBACK);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_UINT32(1, twai_mock_config()->flags.enable_loopback);
	TEST_ASSERT_EQUAL_UINT32(1, twai_mock_config()->flags.enable_self_test);
}

void test_init_failures_are_mapped_and_leave_nothing_behind(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	twai_mock_fail_new(ESP_ERR_INVALID_ARG);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(0, &c));
	twai_mock_fail_new(ESP_ERR_NO_MEM);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NO_RESOURCE, hal_can_init(0, &c));
	twai_mock_fail_new(ESP_ERR_NOT_FOUND);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NO_RESOURCE, hal_can_init(0, &c));
	twai_mock_fail_new(ESP_FAIL);
	TEST_ASSERT_EQUAL_INT(HAL_ERROR, hal_can_init(0, &c));
	twai_mock_fail_new(ESP_OK);

	/* A failure after the node was created must delete it again. */
	twai_mock_fail_enable(ESP_FAIL);
	TEST_ASSERT_EQUAL_INT(HAL_ERROR, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(0, twai_mock_nodes_alive());
	twai_mock_fail_enable(ESP_OK);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(1, twai_mock_nodes_alive());
}

/* ---- transmit --------------------------------------------------------- */

void test_frame_fields_reach_the_bus(void)
{
	hal_can_frame_t std = frame(0x123, false, 3, 0xA5);
	hal_can_frame_t ext = frame(0x1ABCDEF0u, true, 8, 0x3C);
	hal_can_frame_t rtr = frame(0x55, false, 4, 0);
	const twai_mock_wire_frame_t *w;

	rtr.remote = true;
	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &std));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &ext));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &rtr));
	while (twai_mock_complete_tx(true))
		;
	TEST_ASSERT_EQUAL_UINT(3, twai_mock_wire_count());

	w = twai_mock_wire(0);
	TEST_ASSERT_EQUAL_UINT32(0x123, w->id);
	TEST_ASSERT_FALSE(w->ide);
	TEST_ASSERT_FALSE(w->rtr);
	TEST_ASSERT_EQUAL_UINT16(3, w->dlc);
	TEST_ASSERT_EQUAL_UINT8(0xA5, w->data[2]);
	w = twai_mock_wire(1);
	TEST_ASSERT_EQUAL_UINT32(0x1ABCDEF0u, w->id);
	TEST_ASSERT_TRUE(w->ide);
	TEST_ASSERT_EQUAL_UINT16(8, w->dlc);
	TEST_ASSERT_EQUAL_UINT8(0x3C, w->data[7]);
	w = twai_mock_wire(2);
	TEST_ASSERT_TRUE(w->rtr);
	TEST_ASSERT_EQUAL_UINT16(4, w->dlc);
	TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)w->buffer_len);
}

void test_queued_frames_stay_intact_while_slots_are_reused(void)
{
	hal_can_frame_t a = frame(0x10, false, 2, 0x11);
	hal_can_frame_t b = frame(0x20, false, 2, 0x22);
	hal_can_frame_t c = frame(0x30, false, 2, 0x33);
	hal_can_frame_t d = frame(0x40, false, 2, 0x44);

	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &a));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &b));
	/* A leaves the driver and its slot is free again while B still waits. */
	TEST_ASSERT_TRUE(twai_mock_complete_tx(true));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &c));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &d));
	while (twai_mock_complete_tx(true))
		;

	TEST_ASSERT_EQUAL_UINT(4, twai_mock_wire_count());
	TEST_ASSERT_EQUAL_UINT32(0x10, twai_mock_wire(0)->id);
	TEST_ASSERT_EQUAL_UINT8(0x11, twai_mock_wire(0)->data[0]);
	TEST_ASSERT_EQUAL_UINT32(0x20, twai_mock_wire(1)->id);
	TEST_ASSERT_EQUAL_UINT8(0x22, twai_mock_wire(1)->data[1]);
	TEST_ASSERT_EQUAL_UINT32(0x30, twai_mock_wire(2)->id);
	TEST_ASSERT_EQUAL_UINT8(0x33, twai_mock_wire(2)->data[0]);
	TEST_ASSERT_EQUAL_UINT32(0x40, twai_mock_wire(3)->id);
	TEST_ASSERT_EQUAL_UINT8(0x44, twai_mock_wire(3)->data[1]);
}

void test_send_reports_queue_full_and_recovers_space(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	hal_can_frame_t f = frame(0x100, false, 1, 1);
	hal_can_status_t st;

	c.tx_queue_len = 2; /* two queued plus one in the hardware */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_QUEUE_FULL, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_UINT32(3, st.tx_pending);

	TEST_ASSERT_TRUE(twai_mock_complete_tx(true));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_UINT32(3, st.tx_pending);
}

void test_failed_transmissions_are_counted_and_free_their_slot(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	hal_can_frame_t f = frame(0x100, false, 1, 1);
	hal_can_status_t st;
	int i;

	c.tx_queue_len = 1;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	for (i = 0; i < 6; i++) { /* more than the pool: slots must come back */
		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
		TEST_ASSERT_TRUE(twai_mock_complete_tx(false));
	}
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_UINT32(6, st.tx_failed_count);
	TEST_ASSERT_EQUAL_UINT32(0, st.tx_pending);
}

void test_send_errors_are_mapped(void)
{
	hal_can_frame_t f = frame(0x1, false, 0, 0);
	hal_can_frame_t bad_std = frame(0x800, false, 1, 0);
	hal_can_frame_t long_frame = frame(0x1, false, 8, 0);
	hal_can_frame_t rtr_data = frame(0x1, false, 2, 0xFF);

	long_frame.len = 9;
	rtr_data.remote = true;
	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(0, NULL));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(0, &bad_std));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(0, &long_frame));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(0, &rtr_data));
	f.flags = 1;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(0, &f));
	f.flags = 0;
	TEST_ASSERT_EQUAL_INT(0, twai_mock_transmit_calls()); /* never reached the driver */

	twai_mock_fail_transmit(ESP_ERR_INVALID_STATE);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_PERMISSION, hal_can_send(0, &f));
	twai_mock_fail_transmit(ESP_ERR_INVALID_ARG);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(0, &f));
	twai_mock_fail_transmit(ESP_FAIL);
	TEST_ASSERT_EQUAL_INT(HAL_ERROR, hal_can_send(0, &f));
	twai_mock_fail_transmit(ESP_OK);
	/* The failed calls released their slots. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
}

void test_listen_only_and_bus_off_refuse_to_send(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_LISTEN_ONLY);
	hal_can_frame_t f = frame(0x1, false, 0, 0);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_PERMISSION, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(0, twai_mock_transmit_calls());
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(0));

	open_default();
	twai_mock_set_state(TWAI_ERROR_BUS_OFF, 256, 0);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_PERMISSION, hal_can_send(0, &f));
	TEST_ASSERT_EQUAL_INT(0, twai_mock_transmit_calls());
}

/* ---- receive ---------------------------------------------------------- */

void test_received_frames_arrive_in_order_with_all_fields(void)
{
	const uint8_t d1[3] = { 1, 2, 3 };
	const uint8_t d2[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };
	hal_can_frame_t f;

	open_default();
	twai_mock_inject_rx(0x123, false, false, 3, d1);
	twai_mock_inject_rx(0x1FFFFFFFu, true, false, 8, d2);
	twai_mock_inject_rx(0x77, false, true, 5, NULL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 100));
	TEST_ASSERT_EQUAL_UINT32(0x123, f.id);
	TEST_ASSERT_FALSE(f.extended);
	TEST_ASSERT_FALSE(f.remote);
	TEST_ASSERT_EQUAL_UINT8(3, f.len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(d1, f.data, 3);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 100));
	TEST_ASSERT_EQUAL_UINT32(0x1FFFFFFFu, f.id);
	TEST_ASSERT_TRUE(f.extended);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(d2, f.data, 8);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 100));
	TEST_ASSERT_TRUE(f.remote);
	TEST_ASSERT_EQUAL_UINT8(5, f.len);
	TEST_ASSERT_EQUAL_UINT8(0, f.data[0]);
}

/*
 * Regression: the ISR must read exactly one frame per rx_done callback. If the
 * driver returns the previous frame on an empty buffer (twai_mock stale mode),
 * a read loop would queue the same frame again and again.
 */
void test_one_frame_is_queued_once_even_if_the_driver_returns_stale_reads(void)
{
	const uint8_t d[1] = { 0x5A };
	hal_can_frame_t f;

	open_default();
	twai_mock_set_stale_reads(true);
	twai_mock_inject_rx(0x321, false, false, 1, d);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 0));
	TEST_ASSERT_EQUAL_UINT32(0x321, f.id);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(0, &f, 0));
	twai_mock_set_stale_reads(false);
}

void test_receive_times_out(void)
{
	hal_can_frame_t f;
	uint32_t t0;

	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(0, &f, 0));
	t0 = now_ms();
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(0, &f, 40));
	TEST_ASSERT_TRUE(now_ms() - t0 >= 35u);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_receive(0, NULL, 0));
}

void test_receive_queue_overflow_drops_newest_and_counts(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	hal_can_status_t st;
	hal_can_frame_t f;
	uint8_t d = 0;
	int i;

	c.rx_queue_len = 2;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	for (i = 0; i < 5; i++) {
		d = (uint8_t)i;
		twai_mock_inject_rx(0x200, false, false, 1, &d);
	}
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_UINT32(3, st.rx_overflow_count);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 0));
	TEST_ASSERT_EQUAL_UINT8(0, f.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 0));
	TEST_ASSERT_EQUAL_UINT8(1, f.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(0, &f, 0));
}

void test_oversized_dlc_is_clamped_to_eight(void)
{
	const uint8_t d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	hal_can_frame_t f;

	open_default();
	twai_mock_inject_rx(0x1, false, false, 15, d);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 0));
	TEST_ASSERT_EQUAL_UINT8(8, f.len);
}

void test_acceptance_filters_are_applied_on_receive(void)
{
	hal_can_filter_t filters[2] = {
		{ .id = 0x100, .mask = 0x7FF, .extended = false },
		{ .id = 0x1000, .mask = 0x1FFFFFF0u, .extended = true },
	};
	hal_can_frame_t f;
	uint8_t d = 1;

	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(0, filters, 2));
	twai_mock_inject_rx(0x101, false, false, 1, &d); /* no */
	twai_mock_inject_rx(0x100, false, false, 1, &d); /* yes */
	twai_mock_inject_rx(0x1005, true, false, 1, &d); /* yes: inside the mask */
	twai_mock_inject_rx(0x100, true, false, 1, &d); /* no: wrong format */

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 50));
	TEST_ASSERT_EQUAL_UINT32(0x100, f.id);
	TEST_ASSERT_FALSE(f.extended);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 50));
	TEST_ASSERT_EQUAL_UINT32(0x1005, f.id);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(0, &f, 20));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(0, NULL, 0));
	twai_mock_inject_rx(0x101, false, false, 1, &d);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 50));
}

void test_set_filters_validates_arguments(void)
{
	hal_can_filter_t many[HAL_CAN_MAX_FILTERS + 1u];
	hal_can_filter_t bad = { .id = 0x800, .mask = 0x7FF, .extended = false };

	memset(many, 0, sizeof(many));
	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_set_filters(0, NULL, 1));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_can_set_filters(0, many, HAL_CAN_MAX_FILTERS + 1u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_set_filters(0, &bad, 1));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(0, many, HAL_CAN_MAX_FILTERS));
}

/* ---- status, recovery ------------------------------------------------- */

void test_status_maps_driver_states_and_counters(void)
{
	hal_can_status_t st;

	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, st.state);

	twai_mock_set_state(TWAI_ERROR_WARNING, 100, 10);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, st.state);
	TEST_ASSERT_EQUAL_UINT32(100, st.tx_error_counter);
	TEST_ASSERT_EQUAL_UINT32(10, st.rx_error_counter);

	twai_mock_set_state(TWAI_ERROR_PASSIVE, 140, 20);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_PASSIVE, st.state);

	twai_mock_set_state(TWAI_ERROR_BUS_OFF, 256, 20);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_BUS_OFF, st.state);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_get_status(0, NULL));
}

void test_recover_leaves_a_healthy_bus_alone(void)
{
	open_default();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_recover(0));
	TEST_ASSERT_EQUAL_INT(0, twai_mock_recover_calls());
}

void test_recover_restarts_after_bus_off(void)
{
	hal_can_status_t st;
	hal_can_frame_t f = frame(0x1, false, 0, 0);

	open_default();
	twai_mock_set_state(TWAI_ERROR_BUS_OFF, 256, 0);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_recover(0));
	TEST_ASSERT_EQUAL_INT(1, twai_mock_recover_calls());
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(0, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, st.state);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(0, &f));
}

void test_recover_errors_are_mapped(void)
{
	open_default();
	twai_mock_set_state(TWAI_ERROR_BUS_OFF, 256, 0);
	twai_mock_fail_recover(ESP_ERR_NOT_SUPPORTED);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_SUPPORTED, hal_can_recover(0));
	twai_mock_fail_recover(ESP_FAIL);
	TEST_ASSERT_EQUAL_INT(HAL_ERROR, hal_can_recover(0));
	twai_mock_fail_recover(ESP_ERR_INVALID_STATE);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_recover(0)); /* already restarting */
}

/* ---- concurrency ------------------------------------------------------ */

typedef struct receiver {
	hal_status_t result;
	atomic_bool started;
} receiver_t;

static void *receiver_thread(void *arg)
{
	receiver_t *r = arg;
	hal_can_frame_t f;

	atomic_store(&r->started, true);
	r->result = hal_can_receive(0, &f, UINT32_MAX);
	return NULL;
}

void test_deinit_wakes_blocked_receivers(void)
{
	receiver_t r[2];
	pthread_t t[2];
	unsigned i;
	uint32_t t0;

	open_default();
	for (i = 0; i < 2; i++) {
		r[i].result = HAL_OK;
		atomic_init(&r[i].started, false);
	}
	for (i = 0; i < 2; i++)
		TEST_ASSERT_EQUAL_INT(0, pthread_create(&t[i], NULL, receiver_thread, &r[i]));
	for (i = 0; i < 2; i++)
		while (!atomic_load(&r[i].started))
			sleep_ms(1);
	sleep_ms(30); /* both are inside the blocking wait */

	t0 = now_ms();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(0));
	for (i = 0; i < 2; i++) {
		pthread_join(t[i], NULL);
		TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, r[i].result);
	}
	TEST_ASSERT_TRUE(now_ms() - t0 < 1000u);
	TEST_ASSERT_EQUAL_INT(0, twai_mock_nodes_alive());
}

typedef struct injector {
	unsigned count;
} injector_t;

static void *injector_thread(void *arg)
{
	injector_t *inj = arg;
	unsigned i;

	for (i = 0; i < inj->count; i++) {
		uint8_t d[2] = { (uint8_t)i, (uint8_t)(i >> 8) };

		twai_mock_inject_rx(0x300, false, false, 2, d);
		if ((i & 15u) == 15u)
			sleep_ms(1);
	}
	return NULL;
}

void test_frames_from_the_isr_context_arrive_complete_and_in_order(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	injector_t inj = { .count = 300 };
	pthread_t t;
	unsigned i;

	c.rx_queue_len = 512;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(0, &c));
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, injector_thread, &inj));
	for (i = 0; i < inj.count; i++) {
		hal_can_frame_t f;

		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(0, &f, 1000));
		TEST_ASSERT_EQUAL_UINT8((uint8_t)i, f.data[0]);
		TEST_ASSERT_EQUAL_UINT8((uint8_t)(i >> 8), f.data[1]);
	}
	pthread_join(t, NULL);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_init_validates_arguments);
	RUN_TEST(test_second_controller_is_reserved_for_an_external_backend);
	RUN_TEST(test_calls_before_init_and_double_init);
	RUN_TEST(test_init_configures_the_driver);
	RUN_TEST(test_default_queue_depth_and_modes);
	RUN_TEST(test_init_failures_are_mapped_and_leave_nothing_behind);
	RUN_TEST(test_frame_fields_reach_the_bus);
	RUN_TEST(test_one_frame_is_queued_once_even_if_the_driver_returns_stale_reads);
	RUN_TEST(test_queued_frames_stay_intact_while_slots_are_reused);
	RUN_TEST(test_send_reports_queue_full_and_recovers_space);
	RUN_TEST(test_failed_transmissions_are_counted_and_free_their_slot);
	RUN_TEST(test_send_errors_are_mapped);
	RUN_TEST(test_listen_only_and_bus_off_refuse_to_send);
	RUN_TEST(test_received_frames_arrive_in_order_with_all_fields);
	RUN_TEST(test_receive_times_out);
	RUN_TEST(test_receive_queue_overflow_drops_newest_and_counts);
	RUN_TEST(test_oversized_dlc_is_clamped_to_eight);
	RUN_TEST(test_acceptance_filters_are_applied_on_receive);
	RUN_TEST(test_set_filters_validates_arguments);
	RUN_TEST(test_status_maps_driver_states_and_counters);
	RUN_TEST(test_recover_leaves_a_healthy_bus_alone);
	RUN_TEST(test_recover_restarts_after_bus_off);
	RUN_TEST(test_recover_errors_are_mapped);
	RUN_TEST(test_deinit_wakes_blocked_receivers);
	RUN_TEST(test_frames_from_the_isr_context_arrive_complete_and_in_order);
	return UNITY_END();
}
