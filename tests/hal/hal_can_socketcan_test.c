/*
 * CAN HAL tests on Linux SocketCAN
 *
 * Runs the POSIX backend against a real SocketCAN interface. The default is
 * the virtual `vcan0`; HQ_TEST_CAN_IFACE selects another one. Two
 * controllers are opened on the same interface, so they act as two nodes
 * (SocketCAN delivers a frame to every other socket on the interface).
 *
 * When the interface does not exist the test reports a clear SKIP line and
 * exits with 77, which CTest records as skipped (never as a pass). Create the
 * interface once with:
 *
 *   sudo modprobe vcan
 *   sudo ip link add dev vcan0 type vcan
 *   sudo ip link set up vcan0
 */

#include <net/if.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hal_can.h"
#include "hal_posix_can.h"
#include "unity.h"

#define NODE_A ((hal_can_controller_t)0)
#define NODE_B ((hal_can_controller_t)1)
#define SKIP_EXIT_CODE 77

static const char *s_iface = "vcan0";

static hal_can_config_t config(hal_can_mode_t mode)
{
	hal_can_config_t c;

	memset(&c, 0, sizeof(c));
	c.bitrate = 500000u;
	c.mode = mode;
	return c;
}

static hal_can_frame_t frame(uint32_t id, bool extended, uint8_t first)
{
	hal_can_frame_t f;

	memset(&f, 0, sizeof(f));
	f.id = id;
	f.extended = extended;
	f.len = 1u;
	f.data[0] = first;
	return f;
}

static void open_node(hal_can_controller_t node, hal_can_mode_t mode)
{
	hal_can_config_t c = config(mode);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(node, s_iface));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(node, &c));
}

static void open_pair(void)
{
	open_node(NODE_A, HAL_CAN_MODE_NORMAL);
	open_node(NODE_B, HAL_CAN_MODE_NORMAL);
}

/* Discard frames other users of the interface left in a queue. */
static void drain(hal_can_controller_t node)
{
	hal_can_frame_t rx;

	while (hal_can_receive(node, &rx, 0u) == HAL_OK)
		;
}

/*
 * Send with a retry while the transmit queue is full. On a live bus the
 * kernel queue drains only when the other node acknowledges, so a burst can
 * legitimately find it full for a moment.
 */
static hal_status_t send_retry(hal_can_controller_t node,
			       const hal_can_frame_t *tx)
{
	hal_status_t st = HAL_ERR_QUEUE_FULL;
	unsigned attempt;

	for (attempt = 0; attempt < 2000u && st == HAL_ERR_QUEUE_FULL; ++attempt) {
		st = hal_can_send(node, tx);
		if (st == HAL_ERR_QUEUE_FULL) {
			struct timespec pause = { .tv_sec = 0, .tv_nsec = 1000000L };

			nanosleep(&pause, NULL);
		}
	}
	return st;
}

/*
 * Receive the next standard frame with identifier @p id, skipping any other
 * traffic. On a live bus other nodes (the ESP32 heartbeat and echo) share the
 * wire, so an unfiltered receive could return a frame that is not ours.
 */
static hal_status_t receive_id(hal_can_controller_t node, uint32_t id,
			       hal_can_frame_t *rx, uint32_t timeout_ms)
{
	struct timespec start;
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		hal_status_t st = hal_can_receive(node, rx, 10u);
		long elapsed;

		if (st == HAL_OK && !rx->extended && rx->id == id)
			return HAL_OK;
		if (st != HAL_OK && st != HAL_ERR_TIMEOUT)
			return st;
		clock_gettime(CLOCK_MONOTONIC, &now);
		elapsed = (now.tv_sec - start.tv_sec) * 1000L +
			  (now.tv_nsec - start.tv_nsec) / 1000000L;
		if (elapsed >= (long)timeout_ms)
			return HAL_ERR_TIMEOUT;
	}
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

static void test_unknown_interface_fails_cleanly_and_slot_is_reusable(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_A, "nosuchcan9"));
	TEST_ASSERT_EQUAL_INT(HAL_ERROR, hal_can_init(NODE_A, &c));
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, hal_can_deinit(NODE_A));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(NODE_A, s_iface));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_A, &c));
}

static void test_environment_variable_selects_the_interface(void)
{
	hal_can_config_t c = config(HAL_CAN_MODE_NORMAL);

	setenv("HQ_CAN0_IFACE", "nosuchcan9", 1);
	TEST_ASSERT_EQUAL_INT(HAL_ERROR, hal_can_init(NODE_A, &c));
	setenv("HQ_CAN0_IFACE", s_iface, 1);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_init(NODE_A, &c));
	unsetenv("HQ_CAN0_IFACE");
}

static void test_standard_frame_between_two_controllers(void)
{
	hal_can_frame_t tx = frame(0x1A5u, false, 0u);
	hal_can_frame_t rx;

	memcpy(tx.data, "\x11\x22\x33\x44\x55\x66\x77\x88", 8u);
	tx.len = 8u;
	open_pair();
	drain(NODE_B);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT32(0x1A5u, rx.id);
	TEST_ASSERT_FALSE(rx.extended);
	TEST_ASSERT_FALSE(rx.remote);
	TEST_ASSERT_EQUAL_UINT8(8u, rx.len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(tx.data, rx.data, 8u);
}

static void test_extended_and_remote_frames(void)
{
	hal_can_frame_t tx = frame(0x18FEF100u, true, 0xCAu);
	hal_can_frame_t rx;

	open_pair();
	drain(NODE_B);

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT32(0x18FEF100u, rx.id);
	TEST_ASSERT_TRUE(rx.extended);
	TEST_ASSERT_EQUAL_UINT8(0xCAu, rx.data[0]);

	memset(&tx, 0, sizeof(tx));
	tx.id = 0x321u;
	tx.remote = true;
	tx.len = 3u;
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 1000u));
	TEST_ASSERT_TRUE(rx.remote);
	TEST_ASSERT_FALSE(rx.extended);
	TEST_ASSERT_EQUAL_UINT8(3u, rx.len);
}

static void test_frames_arrive_in_order(void)
{
	hal_can_frame_t rx;
	uint8_t i;

	open_pair();
	drain(NODE_B);
	for (i = 0; i < 16u; ++i) {
		hal_can_frame_t tx = frame(0x100u + i, false, i);

		TEST_ASSERT_EQUAL_INT(HAL_OK, send_retry(NODE_A, &tx));
	}
	for (i = 0; i < 16u; ++i) {
		TEST_ASSERT_EQUAL_INT(HAL_OK,
				      receive_id(NODE_B, 0x100u + i, &rx, 2000u));
		TEST_ASSERT_EQUAL_UINT8(i, rx.data[0]);
	}
}

static void test_sender_gets_its_own_frame_only_in_loopback_mode(void)
{
	hal_can_frame_t tx = frame(0x2B0u, false, 0x42u);
	hal_can_frame_t rx;

	open_node(NODE_A, HAL_CAN_MODE_NORMAL);
	open_node(NODE_B, HAL_CAN_MODE_LOOPBACK);
	drain(NODE_A);
	drain(NODE_B);

	TEST_ASSERT_EQUAL_INT(HAL_OK, send_retry(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, receive_id(NODE_B, 0x2B0u, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT8(0x42u, rx.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, receive_id(NODE_A, 0x2B0u, &rx, 50u));

	/* B in loopback mode also receives its own frame. */
	tx.data[0] = 0x43u;
	TEST_ASSERT_EQUAL_INT(HAL_OK, send_retry(NODE_B, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, receive_id(NODE_B, 0x2B0u, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT8(0x43u, rx.data[0]);
}

static void test_listen_only_cannot_send(void)
{
	hal_can_frame_t tx = frame(0x77u, false, 0u);

	open_node(NODE_A, HAL_CAN_MODE_LISTEN_ONLY);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_PERMISSION, hal_can_send(NODE_A, &tx));
}

static void test_acceptance_filters_reach_the_kernel(void)
{
	const hal_can_filter_t group = { 0x580u, 0x780u, false };
	hal_can_frame_t rx;
	hal_can_frame_t tx;

	open_pair();
	drain(NODE_B);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &group, 1u));

	tx = frame(0x605u, false, 1u);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	tx = frame(0x585u, false, 2u);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	/* Same identifier in extended format must not match a standard filter. */
	tx = frame(0x585u, true, 3u);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT8(2u, rx.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 100u));

	/* Clearing the filters accepts everything again. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, NULL, 0u));
	tx = frame(0x605u, false, 4u);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT8(4u, rx.data[0]);
}

static void test_extended_filter_matches_only_extended_frames(void)
{
	const hal_can_filter_t ext = { 0x18FE0000u, 0x1FFF0000u, true };
	hal_can_frame_t rx;
	hal_can_frame_t tx;

	open_pair();
	drain(NODE_B);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_set_filters(NODE_B, &ext, 1u));

	tx = frame(0x18FEF100u, true, 1u);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));
	tx = frame(0x0CF00400u, true, 2u);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_send(NODE_A, &tx));

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_receive(NODE_B, &rx, 1000u));
	TEST_ASSERT_EQUAL_UINT8(1u, rx.data[0]);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, hal_can_receive(NODE_B, &rx, 100u));
}

static void test_receive_timeout(void)
{
	hal_can_frame_t rx;
	struct timespec start;
	struct timespec now;
	long ms;

	open_pair();
	drain(NODE_A);
	clock_gettime(CLOCK_MONOTONIC, &start);
	/* 0x7FE is sent by no node: other traffic on a live bus is skipped. */
	TEST_ASSERT_EQUAL_INT(HAL_ERR_TIMEOUT, receive_id(NODE_A, 0x7FEu, &rx, 80u));
	clock_gettime(CLOCK_MONOTONIC, &now);
	ms = (long)(now.tv_sec - start.tv_sec) * 1000L +
	     (now.tv_nsec - start.tv_nsec) / 1000000L;
	TEST_ASSERT_TRUE_MESSAGE(ms >= 70 && ms < 600, "timeout out of range");
}

typedef struct waiter {
	hal_can_controller_t node;
	hal_status_t result;
} waiter_t;

static void *wait_forever(void *arg)
{
	waiter_t *w = arg;
	hal_can_frame_t rx;

	w->result = hal_can_receive(w->node, &rx, UINT32_MAX);
	return NULL;
}

static void test_deinit_wakes_a_blocked_receiver(void)
{
	waiter_t w = { NODE_B, HAL_ERROR };
	pthread_t thread;
	struct timespec nap = { 0, 50 * 1000000L };

	open_pair();
	drain(NODE_B);
	TEST_ASSERT_EQUAL_INT(0, pthread_create(&thread, NULL, wait_forever, &w));
	nanosleep(&nap, NULL);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_deinit(NODE_B));
	pthread_join(thread, NULL);
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED, w.result);
}

static void test_status_and_recover_on_a_healthy_interface(void)
{
	hal_can_status_t st;

	open_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_get_status(NODE_A, &st));
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, st.state);
	TEST_ASSERT_EQUAL_UINT32(0u, st.tx_pending);
	/* Not bus-off: recovery is a no-op that succeeds. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_can_recover(NODE_A));
}

static void test_simulation_hooks_do_not_apply_to_socketcan(void)
{
	open_node(NODE_A, HAL_CAN_MODE_NORMAL);
	/* The virtual-bus hooks must not silently touch a kernel interface. */
	TEST_ASSERT_EQUAL_INT(HAL_ERR_NOT_INITIALIZED,
			      hal_posix_can_loopback_set_tx_blocked(NODE_A, true));
}

int main(void)
{
	const char *env = getenv("HQ_TEST_CAN_IFACE");

	if (env != NULL && env[0] != '\0')
		s_iface = env;
	if (if_nametoindex(s_iface) == 0u) {
		printf("SKIP: SocketCAN interface '%s' does not exist. Create it with:\n"
		       "  sudo modprobe vcan && sudo ip link add dev vcan0 type vcan "
		       "&& sudo ip link set up vcan0\n",
		       s_iface);
		return SKIP_EXIT_CODE;
	}

	UNITY_BEGIN();

	RUN_TEST(test_unknown_interface_fails_cleanly_and_slot_is_reusable);
	RUN_TEST(test_environment_variable_selects_the_interface);
	RUN_TEST(test_standard_frame_between_two_controllers);
	RUN_TEST(test_extended_and_remote_frames);
	RUN_TEST(test_frames_arrive_in_order);
	RUN_TEST(test_sender_gets_its_own_frame_only_in_loopback_mode);
	RUN_TEST(test_listen_only_cannot_send);
	RUN_TEST(test_acceptance_filters_reach_the_kernel);
	RUN_TEST(test_extended_filter_matches_only_extended_frames);
	RUN_TEST(test_receive_timeout);
	RUN_TEST(test_deinit_wakes_a_blocked_receiver);
	RUN_TEST(test_status_and_recover_on_a_healthy_interface);
	RUN_TEST(test_simulation_hooks_do_not_apply_to_socketcan);

	return UNITY_END();
}
