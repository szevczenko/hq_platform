/*
 * hq_can service tests over the in-process virtual CAN bus
 *
 * Two hq_can instances (controllers 0 and 1) share one virtual bus through
 * hal_posix_can_bind(), so a frame sent by one instance is dispatched to the
 * consumers of the other one exactly as it would be on a real bus. Bus faults
 * are injected with the virtual-bus hooks of hal_posix_can.h.
 *
 *   - lifecycle and argument validation,
 *   - dispatch by identifier and mask, 11/29-bit separation, fan-out,
 *     fixed consumer table,
 *   - transmit: queue full, serialisation of concurrent senders, errors,
 *   - bus-off policy: bounded recovery, failed state, manual recovery,
 *     budget restore, health callbacks,
 *   - ownership of a controller, restart, two independent buses,
 *   - callbacks that call back into the service.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "hal_posix_can.h"
#include "hq_can.h"
#include "unity.h"

#define BUS_A_NODE ((hal_can_controller_t)0)
#define BUS_B_NODE ((hal_can_controller_t)1)

#define LOG_MAX 128u

typedef struct rx_log {
	pthread_mutex_t lock;
	hal_can_frame_t frames[LOG_MAX];
	unsigned count;
} rx_log_t;

typedef struct health_log {
	pthread_mutex_t lock;
	hq_can_health_t from[16];
	hq_can_health_t to[16];
	unsigned count;
} health_log_t;

static void *unblock_after_20ms(void *arg);

static hq_can_t s_a;
static hq_can_t s_b;
static rx_log_t s_log_a;
static rx_log_t s_log_b;
static health_log_t s_health;

static void rx_log_reset(rx_log_t *log)
{
	pthread_mutex_init(&log->lock, NULL);
	log->count = 0;
}

static void rx_collect(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	rx_log_t *log = user;

	(void)can;
	pthread_mutex_lock(&log->lock);
	if (log->count < LOG_MAX)
		log->frames[log->count++] = *frame;
	pthread_mutex_unlock(&log->lock);
}

static unsigned rx_count(rx_log_t *log)
{
	unsigned n;

	pthread_mutex_lock(&log->lock);
	n = log->count;
	pthread_mutex_unlock(&log->lock);
	return n;
}

static void health_collect(hq_can_t *can, hq_can_health_t from,
			   hq_can_health_t to, void *user)
{
	health_log_t *log = user;

	(void)can;
	pthread_mutex_lock(&log->lock);
	if (log->count < 16u) {
		log->from[log->count] = from;
		log->to[log->count] = to;
		log->count++;
	}
	pthread_mutex_unlock(&log->lock);
}

static unsigned health_count(void)
{
	unsigned n;

	pthread_mutex_lock(&s_health.lock);
	n = s_health.count;
	pthread_mutex_unlock(&s_health.lock);
	return n;
}

static void sleep_ms(unsigned ms)
{
	struct timespec ts = { .tv_sec = ms / 1000u,
			       .tv_nsec = (long)(ms % 1000u) * 1000000L };

	nanosleep(&ts, NULL);
}

static bool wait_rx(rx_log_t *log, unsigned count, unsigned timeout_ms)
{
	unsigned waited;

	for (waited = 0; waited < timeout_ms; waited++) {
		if (rx_count(log) >= count)
			return true;
		sleep_ms(1);
	}
	return rx_count(log) >= count;
}

static bool wait_health(hq_can_t *can, hq_can_health_t want, unsigned timeout_ms)
{
	hq_can_info_t info;
	unsigned waited;

	for (waited = 0; waited < timeout_ms; waited++) {
		if (hq_can_get_info(can, &info) == HQ_CAN_OK &&
		    info.health == want)
			return true;
		sleep_ms(1);
	}
	return false;
}

static hal_can_frame_t make_frame(uint32_t id, bool extended, uint8_t len,
				  uint8_t fill)
{
	hal_can_frame_t f;

	memset(&f, 0, sizeof(f));
	f.id = id;
	f.extended = extended;
	f.len = len;
	memset(f.data, fill, len <= HAL_CAN_MAX_DATA_LEN ? len : HAL_CAN_MAX_DATA_LEN);
	return f;
}

static hal_can_filter_t filter(uint32_t id, uint32_t mask, bool extended)
{
	hal_can_filter_t f = { .id = id, .mask = mask, .extended = extended };

	return f;
}

/* Fast supervision so the policy tests finish quickly. */
static hq_can_config_t fast_config(hal_can_controller_t controller)
{
	hq_can_config_t c;

	hq_can_config_default(&c, controller);
	c.rx_poll_ms = 5u;
	c.recovery_backoff_ms = 10u;
	c.recovery_stable_ms = 60u;
	return c;
}

static void start_pair_with(const hq_can_config_t *a, const hq_can_config_t *b)
{
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(0, "loop:test"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(1, "loop:test"));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_a, a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_b, b));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&s_b));
}

static void start_pair(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);

	start_pair_with(&a, &b);
}

void setUp(void)
{
	memset(&s_a, 0, sizeof(s_a));
	memset(&s_b, 0, sizeof(s_b));
	rx_log_reset(&s_log_a);
	rx_log_reset(&s_log_b);
	pthread_mutex_init(&s_health.lock, NULL);
	s_health.count = 0;
}

void tearDown(void)
{
	(void)hq_can_deinit(&s_a);
	(void)hq_can_deinit(&s_b);
}

/* ---- configuration, lifecycle ---------------------------------------- */

void test_config_default_values(void)
{
	hq_can_config_t c;

	memset(&c, 0xAA, sizeof(c));
	hq_can_config_default(&c, 1);
	TEST_ASSERT_EQUAL_UINT8(1, c.controller);
	TEST_ASSERT_EQUAL_UINT32(500000u, c.hal.bitrate);
	TEST_ASSERT_EQUAL_INT(HAL_CAN_MODE_NORMAL, c.hal.mode);
	TEST_ASSERT_EQUAL_UINT8(5, c.recovery_max_retries);
	TEST_ASSERT_TRUE(c.recovery_backoff_ms > 0u);
	TEST_ASSERT_TRUE(c.rx_poll_ms > 0u);
	TEST_ASSERT_NULL(c.on_health);
	hq_can_config_default(NULL, 0);
}

void test_init_rejects_bad_arguments(void)
{
	hq_can_config_t c = fast_config(0);

	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_init(NULL, &c));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_init(&s_a, NULL));
	c.controller = HAL_CAN_MAX_CONTROLLERS;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_init(&s_a, &c));
	c = fast_config(0);
	c.hal.bitrate = 0;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_init(&s_a, &c));
	c = fast_config(0);
	c.rx_poll_ms = 0;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_init(&s_a, &c));
}

void test_lifecycle_state_errors(void)
{
	hq_can_config_t c = fast_config(0);
	hal_can_frame_t f = make_frame(0x100, false, 1, 1);
	hq_can_info_t info;

	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_start(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_stop(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_deinit(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_get_info(&s_a, &info));

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_a, &c));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_init(&s_a, &c));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_stop(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_get_info(&s_a, &info));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_STOPPED, info.health);

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_start(&s_a));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_OK, 500));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_stop(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_stop(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_deinit(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_deinit(&s_a));
}

void test_null_handle_is_rejected_everywhere(void)
{
	hal_can_frame_t f = make_frame(1, false, 0, 0);
	hal_can_filter_t flt = filter(0, 0, false);
	hq_can_info_t info;

	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_start(NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_stop(NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_deinit(NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_send(NULL, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_subscribe(NULL, &flt, rx_collect, NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_unsubscribe(NULL, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_recover(NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_get_info(NULL, &info));
}

/* ---- dispatch --------------------------------------------------------- */

void test_frame_is_sent_and_dispatched_to_the_other_instance(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x123, false, 3, 0x5A);

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));

	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));
	TEST_ASSERT_EQUAL_UINT32(0x123, s_log_b.frames[0].id);
	TEST_ASSERT_EQUAL_UINT8(3, s_log_b.frames[0].len);
	TEST_ASSERT_EQUAL_UINT8(0x5A, s_log_b.frames[0].data[2]);
	TEST_ASSERT_EQUAL_UINT(0, rx_count(&s_log_a));
}

void test_dispatch_by_identifier_and_mask(void)
{
	hal_can_filter_t exact = filter(0x100, 0x7FF, false);
	hal_can_filter_t range = filter(0x200, 0x7F0, false);
	hal_can_frame_t f;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &exact, rx_collect, &s_log_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &range, rx_collect, &s_log_b, NULL));

	f = make_frame(0x100, false, 1, 1);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	f = make_frame(0x101, false, 1, 2); /* matches neither */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	f = make_frame(0x205, false, 1, 3); /* inside the 0x200..0x20F range */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	f = make_frame(0x210, false, 1, 4); /* just outside */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));

	TEST_ASSERT_TRUE(wait_rx(&s_log_a, 1, 500));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));
	sleep_ms(50);
	TEST_ASSERT_EQUAL_UINT(1, rx_count(&s_log_a));
	TEST_ASSERT_EQUAL_UINT32(0x100, s_log_a.frames[0].id);
	TEST_ASSERT_EQUAL_UINT(1, rx_count(&s_log_b));
	TEST_ASSERT_EQUAL_UINT32(0x205, s_log_b.frames[0].id);
}

void test_standard_and_extended_identifiers_do_not_mix(void)
{
	hal_can_filter_t std = filter(0x123, 0x7FF, false);
	hal_can_filter_t ext = filter(0x123, 0x1FFFFFFF, true);
	hal_can_frame_t f;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &std, rx_collect, &s_log_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &ext, rx_collect, &s_log_b, NULL));

	f = make_frame(0x123, true, 1, 1);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));
	f = make_frame(0x123, false, 1, 2);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_a, 1, 500));
	sleep_ms(30);

	TEST_ASSERT_EQUAL_UINT(1, rx_count(&s_log_a));
	TEST_ASSERT_FALSE(s_log_a.frames[0].extended);
	TEST_ASSERT_EQUAL_UINT(1, rx_count(&s_log_b));
	TEST_ASSERT_TRUE(s_log_b.frames[0].extended);
}

void test_remote_frames_reach_consumers(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x77, false, 4, 0);

	f.remote = true;
	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));
	TEST_ASSERT_TRUE(s_log_b.frames[0].remote);
	TEST_ASSERT_EQUAL_UINT8(4, s_log_b.frames[0].len);
}

void test_frame_goes_to_every_matching_consumer(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_filter_t one = filter(0x42, 0x7FF, false);
	hal_can_frame_t f = make_frame(0x42, false, 1, 9);

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &one, rx_collect, &s_log_b, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_a, 1, 500));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));
}

void test_unmatched_frames_are_counted(void)
{
	hal_can_filter_t one = filter(0x42, 0x7FF, false);
	hal_can_frame_t f = make_frame(0x43, false, 0, 0);
	hq_can_info_t info;
	unsigned waited;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &one, rx_collect, &s_log_b, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	for (waited = 0; waited < 500; waited++) {
		(void)hq_can_get_info(&s_b, &info);
		if (info.rx_frames >= 1u)
			break;
		sleep_ms(1);
	}
	TEST_ASSERT_EQUAL_UINT32(1, info.rx_frames);
	TEST_ASSERT_EQUAL_UINT32(1, info.rx_unmatched);
	TEST_ASSERT_EQUAL_UINT(0, rx_count(&s_log_b));
}

void test_consumer_table_is_fixed_and_slots_are_reused(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hq_can_consumer_t ids[HQ_CAN_MAX_CONSUMERS];
	hq_can_consumer_t extra = HQ_CAN_CONSUMER_INVALID;
	hq_can_consumer_t again = HQ_CAN_CONSUMER_INVALID;
	hq_can_config_t c = fast_config(0);
	size_t i;

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_a, &c));
	for (i = 0; i < HQ_CAN_MAX_CONSUMERS; i++)
		TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_subscribe(&s_a, &any,
								  rx_collect, &s_log_a, &ids[i]));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_NO_RESOURCE,
			      hq_can_subscribe(&s_a, &any, rx_collect, &s_log_a, &extra));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_a, ids[2]));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_a, &any, rx_collect, &s_log_a, &again));
	TEST_ASSERT_EQUAL_INT(ids[2], again);
}

void test_subscribe_and_unsubscribe_validate_arguments(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_filter_t big_std = filter(0x800, 0x7FF, false);
	hal_can_filter_t big_mask = filter(0x1, 0x800, false);
	hal_can_filter_t big_ext = filter(0x20000000u, 0, true);
	hq_can_config_t c = fast_config(0);
	hq_can_consumer_t id;

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_a, &c));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_subscribe(&s_a, NULL, rx_collect, NULL, &id));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_subscribe(&s_a, &any, NULL, NULL, &id));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_subscribe(&s_a, &big_std, rx_collect, NULL, &id));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_subscribe(&s_a, &big_mask, rx_collect, NULL, &id));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_subscribe(&s_a, &big_ext, rx_collect, NULL, &id));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_unsubscribe(&s_a, -1));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT,
			      hq_can_unsubscribe(&s_a, (hq_can_consumer_t)HQ_CAN_MAX_CONSUMERS));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_unsubscribe(&s_a, 0));
}

void test_unsubscribed_consumer_gets_nothing(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x10, false, 0, 0);
	hq_can_consumer_t gone;
	hq_can_consumer_t kept;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_a, &gone));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, &kept));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_unsubscribe(&s_b, gone));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));
	sleep_ms(30);
	TEST_ASSERT_EQUAL_UINT(0, rx_count(&s_log_a));
}

/* ---- transmit --------------------------------------------------------- */

void test_send_queue_full_is_reported_and_counted(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x300, false, 1, 1);
	hq_can_info_t info;
	uint32_t t0;
	struct timespec t1;
	struct timespec t2;

	a.hal.tx_queue_len = 2;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_tx_blocked(0, true));

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_QUEUE_FULL, hq_can_send(&s_a, &f, 0));

	/* With a timeout the call keeps trying, then gives up. */
	clock_gettime(CLOCK_MONOTONIC, &t1);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_QUEUE_FULL, hq_can_send(&s_a, &f, 40));
	clock_gettime(CLOCK_MONOTONIC, &t2);
	t0 = (uint32_t)((t2.tv_sec - t1.tv_sec) * 1000 +
			(t2.tv_nsec - t1.tv_nsec) / 1000000);
	TEST_ASSERT_TRUE(t0 >= 35u);

	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(2, info.tx_frames);
	TEST_ASSERT_EQUAL_UINT32(2, info.tx_queue_full);

	/* Draining the queue frees it again and nothing was lost or reordered. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_tx_blocked(0, false));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 2, 500));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
}

void test_send_waits_for_queue_space_within_timeout(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hal_can_frame_t f = make_frame(0x300, false, 1, 1);

	a.hal.tx_queue_len = 1;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_tx_blocked(0, true));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_QUEUE_FULL, hq_can_send(&s_a, &f, 0));

	/* Free the queue from another thread while the sender is waiting. */
	{
		pthread_t t;

		TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, unblock_after_20ms, NULL));
		TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 1000));
		pthread_join(t, NULL);
	}
}

static void *unblock_after_20ms(void *arg)
{
	(void)arg;
	sleep_ms(20);
	(void)hal_posix_can_loopback_set_tx_blocked(0, false);
	return NULL;
}

void test_send_rejects_malformed_frames(void)
{
	hal_can_frame_t f = make_frame(0x800, false, 1, 0);

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_send(&s_a, NULL, 0));
	f = make_frame(0x1, false, 9, 0);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_send(&s_a, &f, 0));
}

void test_listen_only_instance_cannot_send(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hal_can_frame_t f = make_frame(0x1, false, 0, 0);
	hq_can_info_t info;

	a.hal.mode = HAL_CAN_MODE_LISTEN_ONLY;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_REFUSED, hq_can_send(&s_a, &f, 0));
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(1, info.tx_errors);
	TEST_ASSERT_EQUAL_UINT32(0, info.tx_frames);
}

void test_send_while_bus_off_reports_bus_off(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hal_can_frame_t f = make_frame(0x1, false, 0, 0);

	a.recovery_max_retries = 0;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_BUS_OFF, 255, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_BUS_OFF, hq_can_send(&s_a, &f, 0));
}

typedef struct sender_args {
	hq_can_t *can;
	uint32_t id;
	unsigned frames;
} sender_args_t;

static void *sender_thread(void *arg)
{
	sender_args_t *s = arg;
	unsigned i;

	for (i = 0; i < s->frames; i++) {
		hal_can_frame_t f = make_frame(s->id, false, 1, (uint8_t)i);

		if (hq_can_send(s->can, &f, 1000) != HQ_CAN_OK)
			break;
	}
	return NULL;
}

void test_concurrent_senders_are_serialised_and_keep_their_order(void)
{
	enum { THREADS = 4, FRAMES = 25 };
	hal_can_filter_t any = filter(0, 0, false);
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	sender_args_t args[THREADS];
	pthread_t threads[THREADS];
	uint8_t next[THREADS] = { 0 };
	unsigned i;

	b.hal.rx_queue_len = 256;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));
	for (i = 0; i < THREADS; i++) {
		args[i].can = &s_a;
		args[i].id = 0x400u + i;
		args[i].frames = FRAMES;
		TEST_ASSERT_EQUAL_INT(0, pthread_create(&threads[i], NULL,
							sender_thread, &args[i]));
	}
	for (i = 0; i < THREADS; i++)
		pthread_join(threads[i], NULL);

	TEST_ASSERT_TRUE(wait_rx(&s_log_b, THREADS * FRAMES, 2000));
	TEST_ASSERT_EQUAL_UINT(THREADS * FRAMES, rx_count(&s_log_b));
	for (i = 0; i < THREADS * FRAMES; i++) {
		unsigned t = s_log_b.frames[i].id - 0x400u;

		TEST_ASSERT_TRUE(t < THREADS);
		TEST_ASSERT_EQUAL_UINT8(next[t], s_log_b.frames[i].data[0]);
		next[t]++;
	}
}

/* ---- bus-off policy --------------------------------------------------- */

void test_error_passive_is_reported_as_degraded(void)
{
	start_pair();
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_ERROR_PASSIVE, 130, 5));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_DEGRADED, 500));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_ERROR_ACTIVE, 0, 0));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_OK, 500));
}

void test_bus_off_recovers_automatically_and_reports_each_step(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hal_can_frame_t f = make_frame(0x1, false, 0, 0);
	hq_can_info_t info;

	a.on_health = health_collect;
	a.on_health_user = &s_health;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_UINT(1, health_count()); /* STOPPED -> OK */

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_BUS_OFF, 255, 0));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_RECOVERING, 500));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_OK, 1000));

	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(1, info.bus_off_events);
	TEST_ASSERT_EQUAL_UINT32(1, info.recovery_attempts);
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, info.hal.state);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));

	pthread_mutex_lock(&s_health.lock);
	TEST_ASSERT_EQUAL_UINT(3, s_health.count);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_OK, s_health.from[1]);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_RECOVERING, s_health.to[1]);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_RECOVERING, s_health.from[2]);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_OK, s_health.to[2]);
	pthread_mutex_unlock(&s_health.lock);
}

void test_recovery_is_bounded_then_failed_until_manual_recover(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hq_can_info_t info;
	unsigned settle;

	a.recovery_max_retries = 3;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_recover_fails(0, true));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_BUS_OFF, 255, 0));

	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_FAILED, 3000));
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(3, info.recovery_attempts);
	TEST_ASSERT_EQUAL_UINT32(1, info.bus_off_events);

	/* The budget is spent: no further attempts happen on their own. */
	for (settle = 0; settle < 100; settle++)
		sleep_ms(1);
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(3, info.recovery_attempts);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_FAILED, info.health);

	/* A manual request is the way out once the cause is gone. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_recover_fails(0, false));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_recover(&s_a));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_OK, 1000));
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(4, info.recovery_attempts);
}

void test_automatic_recovery_can_be_disabled(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hq_can_info_t info;

	a.recovery_max_retries = 0;
	a.recovery_backoff_ms = 10000u; /* FAILED must not wait for a back-off */
	a.on_health = health_collect;
	a.on_health_user = &s_health;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_BUS_OFF, 255, 0));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_FAILED, 1000));
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(0, info.recovery_attempts);
	TEST_ASSERT_EQUAL_UINT32(1, info.bus_off_events);
	/* STOPPED -> OK at start, then straight OK -> FAILED. */
	pthread_mutex_lock(&s_health.lock);
	TEST_ASSERT_EQUAL_UINT(2, s_health.count);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_OK, s_health.from[1]);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_FAILED, s_health.to[1]);
	pthread_mutex_unlock(&s_health.lock);

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_recover(&s_a));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_OK, 1000));
}

void test_recover_does_nothing_when_the_bus_is_fine(void)
{
	hq_can_info_t info;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_recover(&s_a));
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT32(0, info.recovery_attempts);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_OK, info.health);
}

void test_retry_budget_is_restored_after_a_stable_period(void)
{
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hq_can_info_t info;
	unsigned waited;

	a.recovery_max_retries = 2;
	start_pair_with(&a, &b);
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_BUS_OFF, 255, 0));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_RECOVERING, 500));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_OK, 1000));
	(void)hq_can_get_info(&s_a, &info);
	TEST_ASSERT_EQUAL_UINT8(1, info.recovery_streak);

	for (waited = 0; waited < 1000; waited++) {
		(void)hq_can_get_info(&s_a, &info);
		if (info.recovery_streak == 0u)
			break;
		sleep_ms(1);
	}
	TEST_ASSERT_EQUAL_UINT8(0, info.recovery_streak);
	TEST_ASSERT_EQUAL_UINT32(1, info.recovery_attempts);
}

/* ---- ownership, restart, several buses ------------------------------- */

void test_controller_has_one_owner_and_is_found_by_index(void)
{
	static hq_can_t second;
	hq_can_config_t c = fast_config(BUS_A_NODE);

	memset(&second, 0, sizeof(second));
	start_pair();
	TEST_ASSERT_TRUE(hq_can_find(0) == &s_a);
	TEST_ASSERT_TRUE(hq_can_find(1) == &s_b);
	TEST_ASSERT_NULL(hq_can_find(HAL_CAN_MAX_CONTROLLERS));

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&second, &c));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_start(&second));
	TEST_ASSERT_TRUE(hq_can_find(0) == &s_a);

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_stop(&s_a));
	TEST_ASSERT_NULL(hq_can_find(0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&second));
	TEST_ASSERT_TRUE(hq_can_find(0) == &second);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_deinit(&second));
}

void test_restart_keeps_consumers_and_resets_counters(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x55, false, 1, 1);
	hq_can_info_t info;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 1, 500));

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_stop(&s_b));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_get_info(&s_b, &info));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_STOPPED, info.health);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_STATE, hq_can_send(&s_b, &f, 0));

	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&s_b));
	(void)hq_can_get_info(&s_b, &info);
	TEST_ASSERT_EQUAL_UINT32(0, info.rx_frames);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_b, 2, 500));
}

void test_no_callback_runs_after_stop_returns(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x55, false, 1, 1);
	unsigned after;
	unsigned i;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));
	for (i = 0; i < 20; i++)
		TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 100));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_stop(&s_b));
	after = rx_count(&s_log_b);
	sleep_ms(50);
	TEST_ASSERT_EQUAL_UINT(after, rx_count(&s_log_b));
}

void test_two_buses_are_independent_instances(void)
{
	hal_can_filter_t any = filter(0, 0, false);
	hq_can_config_t a = fast_config(BUS_A_NODE);
	hq_can_config_t b = fast_config(BUS_B_NODE);
	hal_can_frame_t f = make_frame(0x66, false, 1, 1);
	hq_can_info_t info_a;
	hq_can_info_t info_b;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(0, "loop:bus_one"));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(1, "loop:bus_two"));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_a, &a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(&s_b, &b));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(&s_b));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_a, &any, rx_collect, &s_log_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_b, &any, rx_collect, &s_log_b, NULL));

	/* Each instance sees only its own consumers and its own counters. */
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	sleep_ms(60);
	TEST_ASSERT_EQUAL_UINT(0, rx_count(&s_log_a));
	TEST_ASSERT_EQUAL_UINT(0, rx_count(&s_log_b));

	/* A fault on one bus does not touch the other. */
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_recover_fails(0, true));
	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_loopback_set_bus_state(
					      0, HAL_CAN_STATE_BUS_OFF, 255, 0));
	TEST_ASSERT_TRUE(wait_health(&s_a, HQ_CAN_HEALTH_RECOVERING, 500));
	(void)hq_can_get_info(&s_a, &info_a);
	(void)hq_can_get_info(&s_b, &info_b);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_HEALTH_OK, info_b.health);
	TEST_ASSERT_EQUAL_UINT32(0, info_b.bus_off_events);
	TEST_ASSERT_EQUAL_UINT32(1, info_a.tx_frames);
	TEST_ASSERT_EQUAL_UINT32(0, info_b.tx_frames);
}

void test_deinit_stops_a_running_instance(void)
{
	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_deinit(&s_a));
	TEST_ASSERT_NULL(hq_can_find(0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_deinit(&s_b));
}

void test_get_info_validates_arguments_and_reports_counters(void)
{
	hal_can_frame_t f = make_frame(0x1, false, 0, 0);
	hq_can_info_t info;

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_ERR_INVALID_ARGUMENT, hq_can_get_info(&s_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_get_info(&s_a, &info));
	TEST_ASSERT_EQUAL_UINT32(1, info.tx_frames);
	TEST_ASSERT_EQUAL_INT(HAL_CAN_STATE_ERROR_ACTIVE, info.hal.state);
	TEST_ASSERT_EQUAL_STRING("ok", hq_can_health_name(info.health));
	TEST_ASSERT_EQUAL_STRING("stopped", hq_can_health_name(HQ_CAN_HEALTH_STOPPED));
	TEST_ASSERT_EQUAL_STRING("degraded", hq_can_health_name(HQ_CAN_HEALTH_DEGRADED));
	TEST_ASSERT_EQUAL_STRING("recovering", hq_can_health_name(HQ_CAN_HEALTH_RECOVERING));
	TEST_ASSERT_EQUAL_STRING("failed", hq_can_health_name(HQ_CAN_HEALTH_FAILED));
}

/* ---- callbacks that call back into the service ----------------------- */

static void echo_cb(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	hal_can_frame_t reply = *frame;

	(void)user;
	reply.id = frame->id + 1u;
	(void)hq_can_send(can, &reply, 100);
}

void test_consumer_may_send_from_its_callback(void)
{
	hal_can_filter_t request = filter(0x700, 0x7FF, false);
	hal_can_filter_t answer = filter(0x701, 0x7FF, false);
	hal_can_frame_t f = make_frame(0x700, false, 2, 0x11);

	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_subscribe(&s_b, &request, echo_cb, NULL, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_a, &answer, rx_collect, &s_log_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_TRUE(wait_rx(&s_log_a, 1, 500));
	TEST_ASSERT_EQUAL_UINT32(0x701, s_log_a.frames[0].id);
	TEST_ASSERT_EQUAL_UINT8(0x11, s_log_a.frames[0].data[0]);
}

typedef struct once_ctx {
	hq_can_consumer_t id;
	unsigned calls;
} once_ctx_t;

static void once_cb(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	once_ctx_t *ctx = user;

	(void)frame;
	ctx->calls++;
	(void)hq_can_unsubscribe(can, ctx->id);
}

void test_consumer_may_unsubscribe_itself_from_its_callback(void)
{
	static once_ctx_t ctx;
	hal_can_filter_t any = filter(0, 0, false);
	hal_can_frame_t f = make_frame(0x1, false, 0, 0);
	hq_can_info_t info;
	unsigned i;

	ctx.calls = 0;
	start_pair();
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_subscribe(&s_b, &any, once_cb, &ctx, &ctx.id));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_a, &f, 0));
	for (i = 0; i < 500; i++) {
		(void)hq_can_get_info(&s_b, &info);
		if (info.rx_frames >= 2u)
			break;
		sleep_ms(1);
	}
	TEST_ASSERT_EQUAL_UINT32(2, info.rx_frames);
	TEST_ASSERT_EQUAL_UINT(1, ctx.calls);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_config_default_values);
	RUN_TEST(test_init_rejects_bad_arguments);
	RUN_TEST(test_lifecycle_state_errors);
	RUN_TEST(test_null_handle_is_rejected_everywhere);
	RUN_TEST(test_frame_is_sent_and_dispatched_to_the_other_instance);
	RUN_TEST(test_dispatch_by_identifier_and_mask);
	RUN_TEST(test_standard_and_extended_identifiers_do_not_mix);
	RUN_TEST(test_remote_frames_reach_consumers);
	RUN_TEST(test_frame_goes_to_every_matching_consumer);
	RUN_TEST(test_unmatched_frames_are_counted);
	RUN_TEST(test_consumer_table_is_fixed_and_slots_are_reused);
	RUN_TEST(test_subscribe_and_unsubscribe_validate_arguments);
	RUN_TEST(test_unsubscribed_consumer_gets_nothing);
	RUN_TEST(test_send_queue_full_is_reported_and_counted);
	RUN_TEST(test_send_waits_for_queue_space_within_timeout);
	RUN_TEST(test_send_rejects_malformed_frames);
	RUN_TEST(test_listen_only_instance_cannot_send);
	RUN_TEST(test_send_while_bus_off_reports_bus_off);
	RUN_TEST(test_concurrent_senders_are_serialised_and_keep_their_order);
	RUN_TEST(test_error_passive_is_reported_as_degraded);
	RUN_TEST(test_bus_off_recovers_automatically_and_reports_each_step);
	RUN_TEST(test_recovery_is_bounded_then_failed_until_manual_recover);
	RUN_TEST(test_automatic_recovery_can_be_disabled);
	RUN_TEST(test_recover_does_nothing_when_the_bus_is_fine);
	RUN_TEST(test_retry_budget_is_restored_after_a_stable_period);
	RUN_TEST(test_controller_has_one_owner_and_is_found_by_index);
	RUN_TEST(test_restart_keeps_consumers_and_resets_counters);
	RUN_TEST(test_no_callback_runs_after_stop_returns);
	RUN_TEST(test_two_buses_are_independent_instances);
	RUN_TEST(test_deinit_stops_a_running_instance);
	RUN_TEST(test_get_info_validates_arguments_and_reports_counters);
	RUN_TEST(test_consumer_may_send_from_its_callback);
	RUN_TEST(test_consumer_may_unsubscribe_itself_from_its_callback);
	return UNITY_END();
}
