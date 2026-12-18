/*
 * hq_j1939 tests over the in-process virtual CAN bus.
 *
 * Two nodes (hq_can controllers 0 and 1) share one bus. The protocol clock is
 * a fake that the tests advance, so claim waits, BAM pacing and the transport
 * protocol timeouts run in milliseconds of test time; frames still travel in
 * real time through the hq_can receive tasks.
 *
 *   - NAME packing, address claim, contention (lower NAME wins, arbitrary
 *     address, cannot claim), request for address claim,
 *   - single-frame transmit and receive (PDU1 and PDU2, destination filter),
 *   - BAM and RTS/CTS transfers, busy, too long,
 *   - sender and receiver timeouts, abort, bad sequence, oversized RTS.
 */

#include <stdatomic.h>
#include <string.h>

#include "hal_posix_can.h"
#include "hq_j1939.h"
#include "osal_task.h"
#include "unity.h"

#define ADDR_A 0x80u
#define ADDR_FOREIGN 0x70u
#define PGN_PDU2 0x00FEF1u /* broadcast */
#define PGN_PDU1 0x00EF00u /* destination specific */
#define PGN_PDU1_TO_PS 0x00EF80u

static atomic_uint s_clock;
static hq_can_t s_can_a, s_can_b;
static hq_j1939_t s_a, s_b;

typedef struct log {
	atomic_uint messages; /* incremented after the data below is written */
	hq_j1939_msg_t last;
	uint8_t last_data[HQ_J1939_TP_MAX_MESSAGE];
	atomic_uint tx_done;
	hq_j1939_result_t tx_result;
	atomic_uint claims;
	hq_j1939_claim_state_t claim_state;
	uint8_t claim_address;
	atomic_uint tap_claims;
	atomic_uint tap_aborts;
} log_t;

static log_t s_log_a, s_log_b;

static uint32_t fake_now(void *context)
{
	(void)context;
	return atomic_load(&s_clock);
}

static void on_message(hq_j1939_t *j, const hq_j1939_msg_t *msg, void *user)
{
	log_t *log = user;

	(void)j;
	log->last = *msg;
	memcpy(log->last_data, msg->data, msg->length);
	log->last.data = log->last_data;
	atomic_fetch_add(&log->messages, 1u);
}

static void on_tx_done(hq_j1939_t *j, uint32_t pgn, hq_j1939_result_t result,
		       void *user)
{
	log_t *log = user;

	(void)j;
	(void)pgn;
	log->tx_result = result;
	atomic_fetch_add(&log->tx_done, 1u);
}

static void on_claim(hq_j1939_t *j, hq_j1939_claim_state_t state,
		     uint8_t address, void *user)
{
	log_t *log = user;

	(void)j;
	log->claim_state = state;
	log->claim_address = address;
	atomic_fetch_add(&log->claims, 1u);
}

/* Raw tap on a hq_can instance: counts address claims and TP aborts. */
static void tap(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	log_t *log = user;
	uint32_t pf = (frame->id >> 16) & 0xFFu;

	(void)can;
	if (pf == 0xEEu)
		atomic_fetch_add(&log->tap_claims, 1u);
	if (pf == 0xECu && frame->len == 8 && frame->data[0] == 255u)
		atomic_fetch_add(&log->tap_aborts, 1u);
}

static void start_can(hq_can_t *can, hal_can_controller_t controller)
{
	hq_can_config_t config;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(controller, "loop:j1939"));
	hq_can_config_default(&config, controller);
	config.rx_poll_ms = 5;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(can, &config));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(can));
}

static hq_j1939_name_t make_name(uint32_t identity, bool arbitrary)
{
	hq_j1939_name_fields_t f = { 0 };

	f.identity_number = identity;
	f.manufacturer_code = 1;
	f.function = 130;
	f.industry_group = 2;
	f.arbitrary_address_capable = arbitrary;
	return hq_j1939_name_pack(&f);
}

static void init_node(hq_j1939_t *j, hq_can_t *can, log_t *log,
		      hq_j1939_name_t name, uint8_t address)
{
	hq_j1939_config_t config;

	hq_j1939_config_default(&config, can, name);
	config.preferred_address = address;
	config.on_message = on_message;
	config.on_message_user = log;
	config.on_tx_done = on_tx_done;
	config.on_tx_done_user = log;
	config.on_claim = on_claim;
	config.on_claim_user = log;
	config.now_ms = fake_now;
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_init(j, &config));
}

/* Advance test time by @p ms in steps, polling both nodes, letting frames flow. */
static void run(unsigned ms)
{
	unsigned t;

	for (t = 0; t < ms; t += 10) {
		atomic_fetch_add(&s_clock, 10u);
		hq_j1939_poll(&s_a);
		hq_j1939_poll(&s_b);
		osal_task_delay_ms(8);
	}
}

static void claim_both(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_b));
	run(400);
}

static void send_raw(uint8_t priority, uint32_t pf_ps, uint8_t source,
		     const uint8_t *data)
{
	hal_can_frame_t frame;

	memset(&frame, 0, sizeof(frame));
	frame.extended = true;
	frame.id = ((uint32_t)priority << 26) | (pf_ps << 8) | source;
	frame.len = 8;
	memcpy(frame.data, data, 8);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_can_a, &frame, 100));
}

void setUp(void)
{
	hal_can_filter_t any = { .id = 0, .mask = 0, .extended = true };

	memset(&s_log_a, 0, sizeof(s_log_a));
	memset(&s_log_b, 0, sizeof(s_log_b));
	atomic_init(&s_log_a.tap_claims, 0);
	atomic_init(&s_log_a.tap_aborts, 0);
	atomic_init(&s_log_b.tap_claims, 0);
	atomic_init(&s_log_b.tap_aborts, 0);
	atomic_store(&s_clock, 1000u);
	memset(&s_a, 0, sizeof(s_a));
	memset(&s_b, 0, sizeof(s_b));
	start_can(&s_can_a, 0);
	start_can(&s_can_b, 1);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_can_a, &any, tap, &s_log_a, NULL));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_can_b, &any, tap, &s_log_b, NULL));
}

void tearDown(void)
{
	(void)hq_j1939_deinit(&s_a);
	(void)hq_j1939_deinit(&s_b);
	(void)hq_can_deinit(&s_can_a);
	(void)hq_can_deinit(&s_can_b);
	memset(&s_can_a, 0, sizeof(s_can_a));
	memset(&s_can_b, 0, sizeof(s_can_b));
}

/* ---- tests -------------------------------------------------------------- */

static void test_name_packing(void)
{
	hq_j1939_name_fields_t f = { 0 };
	hq_j1939_name_t n;

	f.identity_number = 0x1FFFFFu;
	f.manufacturer_code = 0x7FFu;
	f.ecu_instance = 7;
	f.function_instance = 31;
	f.function = 0xFF;
	f.vehicle_system = 0x7F;
	f.vehicle_system_instance = 15;
	f.industry_group = 7;
	f.arbitrary_address_capable = true;
	n = hq_j1939_name_pack(&f);
	TEST_ASSERT_EQUAL_HEX64(0xFFFFFFFFFFFFFFFFull & ~(1ull << 48), n);

	memset(&f, 0, sizeof(f));
	f.identity_number = 5;
	f.function = 1;
	TEST_ASSERT_EQUAL_HEX64((1ull << 40) | 5u, hq_j1939_name_pack(&f));
	TEST_ASSERT_EQUAL_HEX64(0, hq_j1939_name_pack(NULL));
}

static void test_claim_after_wait_and_silence_before(void)
{
	uint8_t data[3] = { 1, 2, 3 };

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_STATE, hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data, 3));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_a));
	run(100);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_NOT_CLAIMED,
			      hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data, 3));
	TEST_ASSERT_EQUAL_UINT(0, s_log_a.claims);
	run(200);
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.claims);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_CLAIM_CLAIMED, s_log_a.claim_state);
	TEST_ASSERT_EQUAL_UINT8(ADDR_A, s_log_a.claim_address);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data, 3));
}

static void test_single_frame_pdu1_and_pdu2(void)
{
	uint8_t data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, false), 0x90);
	claim_both();

	/* PDU2: broadcast, the destination argument is ignored. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_send(&s_a, PGN_PDU2, 3, 0x11, data, 8));
	run(40);
	TEST_ASSERT_EQUAL_UINT(1, s_log_b.messages);
	TEST_ASSERT_EQUAL_HEX32(PGN_PDU2, s_log_b.last.pgn);
	TEST_ASSERT_EQUAL_UINT8(3, s_log_b.last.priority);
	TEST_ASSERT_EQUAL_UINT8(ADDR_A, s_log_b.last.source);
	TEST_ASSERT_EQUAL_UINT8(255, s_log_b.last.destination);
	TEST_ASSERT_EQUAL_UINT(8, s_log_b.last.length);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(data, s_log_b.last.data, 8);

	/* PDU1 to B, and PDU1 to someone else (not delivered), shorter length. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_send(&s_a, PGN_PDU1, 6, 0x90, data, 3));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_send(&s_a, PGN_PDU1, 6, 0x55, data, 3));
	run(40);
	TEST_ASSERT_EQUAL_UINT(2, s_log_b.messages);
	TEST_ASSERT_EQUAL_HEX32(PGN_PDU1, s_log_b.last.pgn);
	TEST_ASSERT_EQUAL_UINT8(0x90, s_log_b.last.destination);
	TEST_ASSERT_EQUAL_UINT(3, s_log_b.last.length);

	/* Argument checks. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_INVALID_ARGUMENT,
			      hq_j1939_send(&s_a, PGN_PDU1_TO_PS, 6, 0x90, data, 3));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_INVALID_ARGUMENT,
			      hq_j1939_send(&s_a, PGN_PDU2, 8, 255, data, 3));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_TOO_LONG,
			      hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data,
					    HQ_J1939_MAX_MESSAGE + 1u));
}

static void test_contention_arbitrary_address_loser_moves(void)
{
	hq_j1939_info_t info;

	/* A has the lower NAME and keeps 0x80; B can pick another address. */
	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, true), ADDR_A);
	claim_both();

	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_a, &info));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_CLAIM_CLAIMED, info.claim_state);
	TEST_ASSERT_EQUAL_UINT8(ADDR_A, info.address);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_b, &info));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_CLAIM_CLAIMED, info.claim_state);
	TEST_ASSERT_NOT_EQUAL(ADDR_A, info.address);
	TEST_ASSERT_TRUE(info.address >= 128u && info.address <= 247u);
}

static void test_contention_lower_name_wins_even_if_it_starts_second(void)
{
	hq_j1939_info_t info;

	/* B (higher NAME) starts and claims first; A arrives and takes over.
	 * (The arbitrary-address bit is part of the NAME, bit 63: a capable node
	 * always has the higher NAME, so neither node here sets it.) */
	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(9, false), ADDR_A);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_b));
	run(400);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_a));
	run(400);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_a, &info));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_CLAIM_CLAIMED, info.claim_state);
	TEST_ASSERT_EQUAL_UINT8(ADDR_A, info.address);
	/* B lost and cannot move. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_b, &info));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_CLAIM_CANNOT_CLAIM, info.claim_state);
	TEST_ASSERT_EQUAL_UINT8(HQ_J1939_ADDRESS_NULL, info.address);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_NOT_CLAIMED,
			      hq_j1939_send(&s_b, PGN_PDU2, 6, 255, NULL, 0));
}

static void test_request_for_address_claim_is_answered(void)
{
	unsigned before;

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, false), 0x90);
	claim_both();

	before = atomic_load(&s_log_b.tap_claims);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK,
			      hq_j1939_request(&s_b, HQ_J1939_PGN_ADDRESS_CLAIMED, 255));
	run(60);
	/* A answered with its claim; B did not hand the request to the user. */
	TEST_ASSERT_TRUE(atomic_load(&s_log_b.tap_claims) > before);
	TEST_ASSERT_EQUAL_UINT(0, s_log_a.messages);

	/* A request for another PGN does reach the application. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_request(&s_b, PGN_PDU2, ADDR_A));
	run(40);
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.messages);
	TEST_ASSERT_EQUAL_HEX32(HQ_J1939_PGN_REQUEST, s_log_a.last.pgn);
}

static void fill(uint8_t *data, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		data[i] = (uint8_t)(i * 7u + 3u);
}

static void test_bam_transfer(void)
{
	uint8_t data[HQ_J1939_TP_MAX_MESSAGE];
	size_t n = HQ_J1939_MAX_MESSAGE;

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, false), 0x90);
	claim_both();
	fill(data, n);

	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data, 20));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_BUSY,
			      hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data, 20));
	run(300);
	TEST_ASSERT_EQUAL_UINT(1, s_log_b.messages);
	TEST_ASSERT_EQUAL_UINT(20, s_log_b.last.length);
	TEST_ASSERT_EQUAL_UINT8(255, s_log_b.last.destination);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(data, s_log_b.last.data, 20);
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.tx_done);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, s_log_a.tx_result);

	/* The longest configured message. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_send(&s_a, PGN_PDU2, 6, 255, data, n));
	run((unsigned)((n + 6u) / 7u) * 50u + 300u);
	TEST_ASSERT_EQUAL_UINT(2, s_log_b.messages);
	TEST_ASSERT_EQUAL_UINT(n, s_log_b.last.length);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(data, s_log_b.last.data, n);
	TEST_ASSERT_EQUAL_UINT(2, s_log_a.tx_done);
}

static void test_rts_cts_transfer(void)
{
	uint8_t data[200];

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, false), 0x90);
	claim_both();
	fill(data, sizeof(data));

	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK,
			      hq_j1939_send(&s_a, PGN_PDU1, 6, 0x90, data, sizeof(data)));
	run(200);
	TEST_ASSERT_EQUAL_UINT(1, s_log_b.messages);
	TEST_ASSERT_EQUAL_HEX32(PGN_PDU1, s_log_b.last.pgn);
	TEST_ASSERT_EQUAL_UINT8(0x90, s_log_b.last.destination);
	TEST_ASSERT_EQUAL_UINT(sizeof(data), s_log_b.last.length);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(data, s_log_b.last.data, sizeof(data));
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.tx_done);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, s_log_a.tx_result);
	/* And back: the receiver can send as well. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK,
			      hq_j1939_send(&s_b, PGN_PDU1, 6, ADDR_A, data, 50));
	run(200);
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.messages);
	TEST_ASSERT_EQUAL_UINT(50, s_log_a.last.length);
}

static void test_rts_without_a_receiver_times_out(void)
{
	uint8_t data[30];
	hq_j1939_info_t info;

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_a));
	run(300);
	fill(data, sizeof(data));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK,
			      hq_j1939_send(&s_a, PGN_PDU1, 6, 0x90, data, sizeof(data)));
	run(1000);
	TEST_ASSERT_EQUAL_UINT(0, s_log_a.tx_done);
	run(400); /* T3 = 1250 ms */
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.tx_done);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_TIMEOUT, s_log_a.tx_result);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_a, &info));
	TEST_ASSERT_EQUAL_UINT(1, info.tx_tp_failed);
	/* The next transfer is possible again. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK,
			      hq_j1939_send(&s_a, PGN_PDU1, 6, 0x90, data, sizeof(data)));
}

static void test_receiver_aborts_when_the_sender_goes_silent(void)
{
	uint8_t data[60];
	hq_j1939_info_t info;

	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, false), 0x90);
	claim_both();
	fill(data, sizeof(data));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK,
			      hq_j1939_send(&s_a, PGN_PDU1, 6, 0x90, data, sizeof(data)));
	/* Only B runs: A never sends the data packets after the CTS. */
	{
		unsigned t;

		for (t = 0; t < 1500; t += 10) {
			atomic_fetch_add(&s_clock, 10u);
			hq_j1939_poll(&s_b);
			osal_task_delay_ms(5);
		}
	}
	osal_task_delay_ms(30);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_b, &info));
	TEST_ASSERT_EQUAL_UINT(1, info.rx_tp_aborted);
	TEST_ASSERT_EQUAL_UINT(0, s_log_b.messages);
	/* B's abort reached A. */
	TEST_ASSERT_EQUAL_UINT(1, s_log_a.tx_done);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_ABORTED, s_log_a.tx_result);
}

static void test_bad_sequence_and_oversized_rts_are_aborted(void)
{
	hq_j1939_info_t info;
	/* RTS to 0x90: 30 bytes = 5 packets, PGN 0xEF00; from a foreign address. */
	uint8_t rts[8] = { 16, 30, 0, 5, 0xFF, 0x00, 0xEF, 0x00 };
	uint8_t dt2[8] = { 2, 1, 2, 3, 4, 5, 6, 7 };
	uint8_t huge[8] = { 16, 0x2C, 0x01, 43, 0xFF, 0x00, 0xEF, 0x00 }; /* 300 bytes */

	init_node(&s_b, &s_can_b, &s_log_b, make_name(2, false), 0x90);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_b));
	run(300);

	send_raw(7, 0xEC00u | 0x90u, ADDR_FOREIGN, rts);
	osal_task_delay_ms(30);
	send_raw(7, 0xEB00u | 0x90u, ADDR_FOREIGN, dt2); /* seq 2 instead of 1 */
	osal_task_delay_ms(30);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_b, &info));
	TEST_ASSERT_EQUAL_UINT(1, info.rx_tp_aborted);
	TEST_ASSERT_EQUAL_UINT(1, atomic_load(&s_log_a.tap_aborts));

	send_raw(7, 0xEC00u | 0x90u, ADDR_FOREIGN, huge);
	osal_task_delay_ms(30);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_get_info(&s_b, &info));
	TEST_ASSERT_EQUAL_UINT(2, info.rx_tp_aborted);
	TEST_ASSERT_EQUAL_UINT(2, atomic_load(&s_log_a.tap_aborts));
	TEST_ASSERT_EQUAL_UINT(0, s_log_b.messages);
}

static void test_stop_releases_the_address(void)
{
	init_node(&s_a, &s_can_a, &s_log_a, make_name(1, false), ADDR_A);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_a));
	run(300);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_stop(&s_a));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_STATE,
			      hq_j1939_send(&s_a, PGN_PDU2, 6, 255, NULL, 0));
	TEST_ASSERT_EQUAL_INT(HQ_J1939_ERR_STATE, hq_j1939_stop(&s_a));
	/* It can start again and claim again. */
	TEST_ASSERT_EQUAL_INT(HQ_J1939_OK, hq_j1939_start(&s_a));
	run(300);
	TEST_ASSERT_EQUAL_INT(HQ_J1939_CLAIM_CLAIMED, s_log_a.claim_state);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_name_packing);
	RUN_TEST(test_claim_after_wait_and_silence_before);
	RUN_TEST(test_single_frame_pdu1_and_pdu2);
	RUN_TEST(test_contention_arbitrary_address_loser_moves);
	RUN_TEST(test_contention_lower_name_wins_even_if_it_starts_second);
	RUN_TEST(test_request_for_address_claim_is_answered);
	RUN_TEST(test_bam_transfer);
	RUN_TEST(test_rts_cts_transfer);
	RUN_TEST(test_rts_without_a_receiver_times_out);
	RUN_TEST(test_receiver_aborts_when_the_sender_goes_silent);
	RUN_TEST(test_bad_sequence_and_oversized_rts_are_aborted);
	RUN_TEST(test_stop_releases_the_address);
	return UNITY_END();
}
