/*
 * CAN HAL contract tests on the in-process virtual bus
 *
 * Exercises hal_can.h through the POSIX dispatcher and the virtual-bus
 * backend (src/hal/hq_hal/posix/hal_can_loopback.c). No kernel CAN support and
 * no hardware are needed, so the whole contract runs on any host:
 *
 *   - argument and state validation of every call,
 *   - delivery between nodes of one bus, bus isolation, own-frame rules of
 *     NORMAL / LOOPBACK / LISTEN_ONLY,
 *   - 11-bit and 29-bit identifiers, data and remote frames,
 *   - acceptance filters,
 *   - bounded transmit queue ("queue full"), receive overflow accounting,
 *   - bus state, counters and bus-off recovery,
 *   - blocking receive: timeouts, wake-up on deinit, concurrent reader.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "hal_can.h"
#include "hal_posix_can.h"
#include "unity.h"

#define NODE_A ((hal_can_controller_t)0)
#define NODE_B ((hal_can_controller_t)1)

static hal_can_config_t config(hal_can_mode_t mode)
{
	hal_can_config_t c;

	memset(&c, 0, sizeof(c));
	c.bitrate = 500000u;
	c.mode = mode;
	return c;
}

static hal_can_frame_t std_frame(uint32_t id, uint8_t first_byte)
{
	hal_can_frame_t f;

	memset(&f, 0, sizeof(f));
	f.id = id;
	f.len = 1u;
	f.data[0] = first_byte;
	return f;
}

static void open_node(hal_can_controller_t node, const char *bus,
		      hal_can_mode_t mode)
{
	hal_can_config_t c = config(mode);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(node, bus));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(node, &c));
}

static void open_pair(void)
{
	open_node(NODE_A, "loop:t", HAL_CAN_MODE_NORMAL);
	open_node(NODE_B, "loop:t", HAL_CAN_MODE_NORMAL);
}

static long elapsed_ms(const struct timespec *since)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (long)(now.tv_sec - since->tv_sec) * 1000L +
	       (now.tv_nsec - since->tv_nsec) / 1000000L;
}

void setUp(void)
{
}

void tearDown(void)
{
	hal_can_controller_t i;

	for (i = 0; i < HAL_CAN_MAX_CONTROLLERS; ++i) {
		(void)hal_can_deinit(i);
		(void)hal_posix_can_bind(i, NULL);
	}
}

/* -------------------------------------------------------------------- */
/* init / deinit                                                        */
/* -------------------------------------------------------------------- */

static void test_init_validates_arguments(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(NODE_A, NULL));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_can_init(HAL_CAN_MAX_CONTROLLERS, &c));

	c.mode = (hal_can_mode_t)99;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(NODE_A, &c));

	c = config(HAL_CAN_MODE_NORMAL);
	c.bitrate = 0u;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_init(NODE_A, &c));

	c = config(HAL_CAN_MODE_NORMAL);
	c.rx_queue_len = 4096u;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE, hal_can_init(NODE_A, &c));
	c.rx_queue_len = 0u;
	c.tx_queue_len = 4096u;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE, hal_can_init(NODE_A, &c));
}

static void test_init_lifecycle(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_A, "loop"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_A, &c));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_ALREADY_INITIALIZED, hal_can_init(NODE_A, &c));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_ALREADY_INITIALIZED,
			      hal_posix_can_bind(NODE_A, "loop:other"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(NODE_A));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_deinit(NODE_A));
	/* The controller can be opened again after deinit. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_A, &c));
}

static void test_bind_validates_arguments(void)
{
	char too_long[HAL_POSIX_CAN_IFACE_MAX + 1u];

	memset(too_long, 'x', sizeof(too_long));
	too_long[sizeof(too_long) - 1u] = '\0';

	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_posix_can_bind(HAL_CAN_MAX_CONTROLLERS, "loop"));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_posix_can_bind(NODE_A, ""));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT,
			      hal_posix_can_bind(NODE_A, too_long));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_A, NULL));
}

static void test_calls_on_closed_controller(void)
{
	hal_can_frame_t f = std_frame(1u, 0u);
	hal_can_status_t st;

	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_send(NODE_A, &f));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_receive(NODE_A, &f, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED,
			      hal_can_set_filters(NODE_A, NULL, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_recover(NODE_A));
}

static void test_calls_validate_pointers_and_index(void)
{
	hal_can_frame_t f = std_frame(1u, 0u);
	hal_can_filter_t filter = { 0u, 0u, false };

	open_node(NODE_A, "loop:t", HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(NODE_A, NULL));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_receive(NODE_A, NULL, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_get_status(NODE_A, NULL));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_set_filters(NODE_A, NULL, 1u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_can_send(HAL_CAN_MAX_CONTROLLERS, &f));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_can_set_filters(HAL_CAN_MAX_CONTROLLERS, &filter, 1u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE, hal_can_deinit(HAL_CAN_MAX_CONTROLLERS));
}

/* -------------------------------------------------------------------- */
/* frames                                                               */
/* -------------------------------------------------------------------- */

static void test_send_rejects_malformed_frames(void)
{
	hal_can_frame_t f;

	open_pair();

	f = std_frame(HAL_CAN_STD_ID_MAX + 1u, 0u);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(NODE_A, &f));

	f = std_frame(1u, 0u);
	f.extended = true;
	f.id = HAL_CAN_EXT_ID_MAX + 1u;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(NODE_A, &f));

	f = std_frame(1u, 0u);
	f.len = HAL_CAN_MAX_DATA_LEN + 1u;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(NODE_A, &f));

	f = std_frame(1u, 0u);
	f.flags = 1u;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(NODE_A, &f));

	/* A remote frame carries a DLC but no data. */
	f = std_frame(1u, 0xAAu);
	f.remote = true;
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_send(NODE_A, &f));

	/* Nothing malformed reached the peer. */
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &f, 0u));
}

static void test_delivery_standard_frame(void)
{
	hal_can_frame_t tx = std_frame(0x123u, 0u);
	hal_can_frame_t rx;

	memcpy(tx.data, "\x01\x02\x03\x04\x05\x06\x07\x08", 8u);
	tx.len = 8u;
	open_pair();

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	TEST_ASSERT_EQUAL_UINT32(0x123u, rx.id);
	TEST_ASSERT_FALSE(rx.extended);
	TEST_ASSERT_FALSE(rx.remote);
	TEST_ASSERT_EQUAL_UINT8(8u, rx.len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(tx.data, rx.data, 8u);
}

static void test_delivery_extended_and_remote_frames(void)
{
	hal_can_frame_t tx;
	hal_can_frame_t rx;

	open_pair();

	memset(&tx, 0, sizeof(tx));
	tx.id = HAL_CAN_EXT_ID_MAX;
	tx.extended = true;
	tx.len = 2u;
	tx.data[0] = 0xDEu;
	tx.data[1] = 0xADu;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	TEST_ASSERT_EQUAL_UINT32(HAL_CAN_EXT_ID_MAX, rx.id);
	TEST_ASSERT_TRUE(rx.extended);
	TEST_ASSERT_EQUAL_UINT8(2u, rx.len);
	TEST_ASSERT_EQUAL_UINT8(0xADu, rx.data[1]);

	memset(&tx, 0, sizeof(tx));
	tx.id = 0x7FFu;
	tx.remote = true;
	tx.len = 4u;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	TEST_ASSERT_TRUE(rx.remote);
	TEST_ASSERT_EQUAL_UINT8(4u, rx.len);
}

static void test_same_id_standard_and_extended_are_distinct(void)
{
	hal_can_frame_t a = std_frame(0x55u, 1u);
	hal_can_frame_t b = std_frame(0x55u, 2u);
	hal_can_frame_t rx;

	b.extended = true;
	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &a));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &b));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	TEST_ASSERT_FALSE(rx.extended);
	TEST_ASSERT_EQUAL_UINT8(1u, rx.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	TEST_ASSERT_TRUE(rx.extended);
	TEST_ASSERT_EQUAL_UINT8(2u, rx.data[0]);
}

static void test_frames_arrive_in_order(void)
{
	hal_can_frame_t rx;
	uint8_t i;

	open_pair();
	for (i = 0; i < 20u; ++i) {
		hal_can_frame_t tx = std_frame(0x100u + i, i);

		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	}
	for (i = 0; i < 20u; ++i) {
		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
		TEST_ASSERT_EQUAL_UINT32(0x100u + i, rx.id);
		TEST_ASSERT_EQUAL_UINT8(i, rx.data[0]);
	}
}

/* -------------------------------------------------------------------- */
/* modes and bus topology                                               */
/* -------------------------------------------------------------------- */

static void test_sender_does_not_receive_its_own_frame_in_normal_mode(void)
{
	hal_can_frame_t tx = std_frame(0x10u, 0u);
	hal_can_frame_t rx;

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_A, &rx, 0u));
}

static void test_loopback_mode_receives_own_frames_only(void)
{
	hal_can_frame_t tx = std_frame(0x20u, 9u);
	hal_can_frame_t rx;

	open_node(NODE_A, "loop:t", HAL_CAN_MODE_LOOPBACK);
	open_node(NODE_B, "loop:t", HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_A, &rx, 100u));
	TEST_ASSERT_EQUAL_UINT8(9u, rx.data[0]);
	/* The bus is not driven in loopback mode. */
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 0u));
}

static void test_listen_only_receives_but_cannot_send(void)
{
	hal_can_frame_t tx = std_frame(0x30u, 3u);
	hal_can_frame_t rx;

	open_node(NODE_A, "loop:t", HAL_CAN_MODE_NORMAL);
	open_node(NODE_B, "loop:t", HAL_CAN_MODE_LISTEN_ONLY);

	TEST_ASSERT_EQUAL_INT(HAL_ERR_PERMISSION, hal_can_send(NODE_B, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	TEST_ASSERT_EQUAL_UINT8(3u, rx.data[0]);
}

static void test_separate_buses_are_isolated(void)
{
	hal_can_frame_t tx = std_frame(0x40u, 0u);
	hal_can_frame_t rx;

	open_node(NODE_A, "loop:one", HAL_CAN_MODE_NORMAL);
	open_node(NODE_B, "loop:two", HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 10u));
}

static void test_default_binding_is_the_virtual_bus(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	/* No hal_posix_can_bind() and no HQ_CAN0_IFACE: the virtual bus. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_A, &c));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_B, &c));
	{
		hal_can_frame_t tx = std_frame(0x50u, 5u);
		hal_can_frame_t rx;

		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
	}
}

/* -------------------------------------------------------------------- */
/* acceptance filters                                                   */
/* -------------------------------------------------------------------- */

static bool delivered(uint32_t id, bool extended)
{
	hal_can_frame_t tx = std_frame(id, 0u);
	hal_can_frame_t rx;

	tx.extended = extended;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	return hal_can_receive(NODE_B, &rx, 0u) == HAL_OK;
}

static void test_filter_exact_id(void)
{
	const hal_can_filter_t f = { 0x123u, 0x7FFu, false };

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &f, 1u));

	TEST_ASSERT_TRUE(delivered(0x123u, false));
	TEST_ASSERT_FALSE(delivered(0x124u, false));
	TEST_ASSERT_FALSE(delivered(0x122u, false));
}

static void test_filter_mask_matches_a_range(void)
{
	/* CANopen style: every COB-ID of node 5 in the 0x580 function group. */
	const hal_can_filter_t f = { 0x580u, 0x780u, false };

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &f, 1u));

	TEST_ASSERT_TRUE(delivered(0x585u, false));
	TEST_ASSERT_TRUE(delivered(0x5FFu, false));
	TEST_ASSERT_FALSE(delivered(0x605u, false));
	TEST_ASSERT_FALSE(delivered(0x185u, false));
}

static void test_filter_distinguishes_frame_format(void)
{
	const hal_can_filter_t ext_only = { 0u, 0u, true };

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &ext_only, 1u));

	TEST_ASSERT_TRUE(delivered(0x123u, true));
	TEST_ASSERT_FALSE(delivered(0x123u, false));
}

static void test_several_filters_are_ored(void)
{
	const hal_can_filter_t fs[] = { { 0x100u, 0x7FFu, false },
					{ 0x200u, 0x7FFu, false } };

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, fs, 2u));

	TEST_ASSERT_TRUE(delivered(0x100u, false));
	TEST_ASSERT_TRUE(delivered(0x200u, false));
	TEST_ASSERT_FALSE(delivered(0x300u, false));
}

static void test_empty_filter_list_accepts_everything(void)
{
	const hal_can_filter_t f = { 0x100u, 0x7FFu, false };

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &f, 1u));
	TEST_ASSERT_FALSE(delivered(0x300u, false));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, NULL, 0u));
	TEST_ASSERT_TRUE(delivered(0x300u, false));
	TEST_ASSERT_TRUE(delivered(0x300u, true));
}

static void test_filter_arguments_are_validated(void)
{
	hal_can_filter_t many[HAL_CAN_MAX_FILTERS + 1u];
	hal_can_filter_t bad = { HAL_CAN_STD_ID_MAX + 1u, 0u, false };
	size_t i;

	for (i = 0; i < HAL_CAN_MAX_FILTERS + 1u; ++i) {
		many[i].id = (uint32_t)i;
		many[i].mask = 0x7FFu;
		many[i].extended = false;
	}
	open_pair();

	TEST_ASSERT_EQUAL_INT(HAL_OK,
			      hal_can_set_filters(NODE_B, many, HAL_CAN_MAX_FILTERS));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_can_set_filters(NODE_B, many, HAL_CAN_MAX_FILTERS + 1u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT, hal_can_set_filters(NODE_B, &bad, 1u));
	/* An extended identifier is valid in an extended filter. */
	bad.id = HAL_CAN_STD_ID_MAX + 1u;
	bad.extended = true;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &bad, 1u));
}

/* -------------------------------------------------------------------- */
/* queues                                                               */
/* -------------------------------------------------------------------- */

static void test_transmit_queue_full_is_reported_and_recovers(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	hal_can_frame_t tx;
	hal_can_frame_t rx;
	hal_can_status_t st;
	uint8_t i;

	c.tx_queue_len = 4u;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_A, "loop:t"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_A, &c));
	open_node(NODE_B, "loop:t", HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_tx_blocked(NODE_A, true));
	for (i = 0; i < 4u; ++i) {
		tx = std_frame(0x300u + i, i);
		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	}
	tx = std_frame(0x3FFu, 0xFFu);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_QUEUE_FULL, hal_can_send(NODE_A, &tx));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_UINT32(4u, st.tx_pending);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 0u));

	/* Unblocking drains the queue in order, the rejected frame is gone. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_tx_blocked(NODE_A, false));
	for (i = 0; i < 4u; ++i) {
		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
		TEST_ASSERT_EQUAL_UINT32(0x300u + i, rx.id);
	}
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_UINT32(0u, st.tx_pending);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
}

static void test_receive_overflow_drops_newest_and_counts(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	hal_can_frame_t rx;
	hal_can_status_t st;
	uint8_t i;

	c.rx_queue_len = 2u;
	open_node(NODE_A, "loop:t", HAL_CAN_MODE_NORMAL);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_B, "loop:t"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_B, &c));

	for (i = 0; i < 3u; ++i) {
		hal_can_frame_t tx = std_frame(0x400u + i, i);

		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	}
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_B, &st));
	TEST_ASSERT_EQUAL_UINT32(1u, st.rx_overflow_count);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 0u));
	TEST_ASSERT_EQUAL_UINT8(0u, rx.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 0u));
	TEST_ASSERT_EQUAL_UINT8(1u, rx.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 0u));
}

/* -------------------------------------------------------------------- */
/* bus state                                                            */
/* -------------------------------------------------------------------- */

static void test_initial_status_is_error_active(void)
{
	hal_can_status_t st;

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, st.state);
	TEST_ASSERT_EQUAL_UINT32(0u, st.tx_error_counter);
	TEST_ASSERT_EQUAL_UINT32(0u, st.rx_error_counter);
	TEST_ASSERT_EQUAL_UINT32(0u, st.tx_pending);
	TEST_ASSERT_EQUAL_UINT32(0u, st.rx_overflow_count);
	TEST_ASSERT_EQUAL_UINT32(0u, st.tx_failed_count);
}

static void test_error_passive_still_transmits(void)
{
	hal_can_frame_t tx = std_frame(0x60u, 0u);
	hal_can_status_t st;

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      NODE_A, HAL_CAN_STATE_ERROR_PASSIVE, 135u, 10u));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_PASSIVE, st.state);
	TEST_ASSERT_EQUAL_UINT32(135u, st.tx_error_counter);
	TEST_ASSERT_EQUAL_UINT32(10u, st.rx_error_counter);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
}

static void test_bus_off_blocks_sending_until_recovered(void)
{
	hal_can_frame_t tx = std_frame(0x70u, 7u);
	hal_can_frame_t rx;
	hal_can_status_t st;

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      NODE_A, HAL_CAN_STATE_BUS_OFF, 255u, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_BUS_OFF, st.state);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_PERMISSION, hal_can_send(NODE_A, &tx));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_recover(NODE_A));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, st.state);
	TEST_ASSERT_EQUAL_UINT32(0u, st.tx_error_counter);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 100u));
}

static void test_recover_without_bus_off_changes_nothing(void)
{
	hal_can_status_t st;

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      NODE_A, HAL_CAN_STATE_ERROR_PASSIVE, 130u, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_recover(NODE_A));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_PASSIVE, st.state);
	TEST_ASSERT_EQUAL_UINT32(130u, st.tx_error_counter);
}

static void test_simulation_hooks_validate_arguments(void)
{
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED,
			      hal_posix_can_loopback_set_tx_blocked(NODE_A, true));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED,
			      hal_posix_can_loopback_set_bus_state(
				      NODE_A, HAL_CAN_STATE_BUS_OFF, 0u, 0u));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_OUT_OF_RANGE,
			      hal_posix_can_loopback_set_tx_blocked(
				      HAL_CAN_MAX_CONTROLLERS, true));
	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_ERR_INVALID_ARGUMENT,
			      hal_posix_can_loopback_set_bus_state(
				      NODE_A, (hal_can_state_t)9, 0u, 0u));
}

/* -------------------------------------------------------------------- */
/* blocking receive                                                     */
/* -------------------------------------------------------------------- */

static void test_receive_times_out_after_about_the_requested_time(void)
{
	hal_can_frame_t rx;
	struct timespec start;
	long ms;

	open_pair();
	clock_gettime(CLOCK_MONOTONIC, &start);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_A, &rx, 60u));
	ms = elapsed_ms(&start);
	TEST_ASSERT_TRUE_MESSAGE(ms >= 55 && ms < 500, "timeout out of range");
}

static void test_receive_zero_timeout_returns_immediately(void)
{
	hal_can_frame_t rx;
	struct timespec start;

	open_pair();
	clock_gettime(CLOCK_MONOTONIC, &start);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_A, &rx, 0u));
	TEST_ASSERT_TRUE(elapsed_ms(&start) < 50);
}

typedef struct reader_args {
	hal_can_controller_t node;
	uint32_t timeout_ms;
	hal_status_t result;
	uint32_t received;
	uint32_t expected;
} reader_args_t;

static void *wait_once(void *arg)
{
	reader_args_t *a = arg;
	hal_can_frame_t rx;

	a->result = hal_can_receive(a->node, &rx, a->timeout_ms);
	return NULL;
}

static void *read_many(void *arg)
{
	reader_args_t *a = arg;
	hal_can_frame_t rx;

	while (a->received < a->expected) {
		a->result = hal_can_receive(a->node, &rx, 2000u);
		if (a->result != HAL_OK)
			break;
		if (rx.data[0] != (uint8_t)a->received)
			break;
		a->received++;
	}
	return NULL;
}

static void test_blocked_receive_wakes_when_a_frame_arrives(void)
{
	reader_args_t args = { NODE_B, 2000u, HAL_ERROR, 0u, 0u };
	hal_can_frame_t tx = std_frame(0x80u, 0u);
	pthread_t thread;
	struct timespec nap = { 0, 30 * 1000000L };

	open_pair();
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL, wait_once, &args));
	nanosleep(&nap, NULL);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	pthread_join(thread, NULL);
	TEST_ASSERT_EQUAL_INT(HAL_OK, args.result);
}

static void test_deinit_wakes_a_blocked_receiver(void)
{
	reader_args_t args = { NODE_B, UINT32_MAX, HAL_ERROR, 0u, 0u };
	pthread_t thread;
	struct timespec nap = { 0, 30 * 1000000L };

	open_pair();
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL, wait_once, &args));
	nanosleep(&nap, NULL);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(NODE_B));
	pthread_join(thread, NULL);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, args.result);
}

static void test_reader_thread_receives_every_frame_while_main_sends(void)
{
	reader_args_t args = { NODE_B, 0u, HAL_OK, 0u, 200u };
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);
	pthread_t thread;
	uint32_t i;

	/* The receive queue holds every frame, so none can be dropped even if
	 * the reader thread is scheduled late: the test is deterministic. */
	c.rx_queue_len = 256u;
	open_node(NODE_A, "loop:t", HAL_CAN_MODE_NORMAL);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_B, "loop:t"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_B, &c));

	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL, read_many, &args));
	for (i = 0; i < args.expected; ++i) {
		hal_can_frame_t tx = std_frame(0x90u, (uint8_t)i);

		TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	}
	pthread_join(thread, NULL);
	TEST_ASSERT_EQUAL_UINT32(args.expected, args.received);
}

int main(void)
{
	UNITY_BEGIN();

	RUN_TEST(test_init_validates_arguments);
	RUN_TEST(test_init_lifecycle);
	RUN_TEST(test_bind_validates_arguments);
	RUN_TEST(test_calls_on_closed_controller);
	RUN_TEST(test_calls_validate_pointers_and_index);

	RUN_TEST(test_send_rejects_malformed_frames);
	RUN_TEST(test_delivery_standard_frame);
	RUN_TEST(test_delivery_extended_and_remote_frames);
	RUN_TEST(test_same_id_standard_and_extended_are_distinct);
	RUN_TEST(test_frames_arrive_in_order);

	RUN_TEST(test_sender_does_not_receive_its_own_frame_in_normal_mode);
	RUN_TEST(test_loopback_mode_receives_own_frames_only);
	RUN_TEST(test_listen_only_receives_but_cannot_send);
	RUN_TEST(test_separate_buses_are_isolated);
	RUN_TEST(test_default_binding_is_the_virtual_bus);

	RUN_TEST(test_filter_exact_id);
	RUN_TEST(test_filter_mask_matches_a_range);
	RUN_TEST(test_filter_distinguishes_frame_format);
	RUN_TEST(test_several_filters_are_ored);
	RUN_TEST(test_empty_filter_list_accepts_everything);
	RUN_TEST(test_filter_arguments_are_validated);

	RUN_TEST(test_transmit_queue_full_is_reported_and_recovers);
	RUN_TEST(test_receive_overflow_drops_newest_and_counts);

	RUN_TEST(test_initial_status_is_error_active);
	RUN_TEST(test_error_passive_still_transmits);
	RUN_TEST(test_bus_off_blocks_sending_until_recovered);
	RUN_TEST(test_recover_without_bus_off_changes_nothing);
	RUN_TEST(test_simulation_hooks_validate_arguments);

	RUN_TEST(test_receive_times_out_after_about_the_requested_time);
	RUN_TEST(test_receive_zero_timeout_returns_immediately);
	RUN_TEST(test_blocked_receive_wakes_when_a_frame_arrives);
	RUN_TEST(test_deinit_wakes_a_blocked_receiver);
	RUN_TEST(test_reader_thread_receives_every_frame_while_main_sends);

	return UNITY_END();
}
