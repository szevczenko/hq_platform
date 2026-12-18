/*
 * Escape-room reference, end to end on the in-process virtual CAN bus.
 *
 * A gateway (controller 1) and two puzzle nodes share one virtual bus. The
 * HAL has two controllers, so both nodes use the hq_can instance of controller
 * 0 (consumers and transmit are per instance, so this is legal); on hardware
 * each node is its own MCU. MQTT is replaced by a recording publish function and by
 * direct calls of er_gateway_on_mqtt_message(). The tests cover:
 *   - a node's state reaches the gateway and is published,
 *   - a command received over MQTT changes the node state,
 *   - the loss of the game-master heartbeat triggers the node's fail-safe.
 */

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "er_gateway.h"
#include "er_node.h"
#include "hal_posix_can.h"
#include "unity.h"

#define BUS "loop:escape_room"
#define NODE_A 1u
#define NODE_B 2u
#define SITE "s"
#define ROOM "r"
#define DEV "gw"
#define STATE_TOPIC(n) "hq/v1/" SITE "/" ROOM "/" DEV "/puzzle/node" #n "/state"
#define EVENT_TOPIC(n) "hq/v1/" SITE "/" ROOM "/" DEV "/puzzle/node" #n "/event"
#define CMD_TOPIC(n, c) "hq/v1/" SITE "/" ROOM "/" DEV "/puzzle/node" #n "/cmd/" c
#define GM_TOPIC "hq/v1/" SITE "/" ROOM "/gm/heartbeat"

#define LOG_MAX 64

typedef struct pub {
	char topic[ER_GATEWAY_TOPIC_MAX];
	char payload[ER_GATEWAY_PAYLOAD_MAX];
	bool retain;
} pub_t;

static pub_t s_pubs[LOG_MAX];
static unsigned s_pub_count;
static hq_can_t s_can_a, s_can_gw;
static er_node_t s_node_a, s_node_b;
static er_gateway_t s_gw;
static bool s_level_a, s_level_b;
static bool s_publish_fails;
static uint32_t s_clock_offset;

static uint32_t offset_clock(void *context)
{
	(void)context;
	return osal_task_get_time_ms() + s_clock_offset;
}

static bool read_level(void *context)
{
	return *(bool *)context;
}

static bool record(const char *topic, const char *payload, int qos, bool retain,
		   void *user)
{
	(void)qos;
	(void)user;
	if (s_publish_fails) {
		return false;
	}
	if (s_pub_count < LOG_MAX) {
		snprintf(s_pubs[s_pub_count].topic, sizeof(s_pubs[0].topic), "%s",
			 topic);
		snprintf(s_pubs[s_pub_count].payload,
			 sizeof(s_pubs[0].payload), "%s", payload);
		s_pubs[s_pub_count].retain = retain;
		s_pub_count++;
	}
	return true;
}

/* Last publication on @p topic containing @p needle, or NULL. */
static const pub_t *find_pub(const char *topic, const char *needle)
{
	unsigned i;

	for (i = s_pub_count; i > 0; i--) {
		if (strcmp(s_pubs[i - 1].topic, topic) == 0 &&
		    strstr(s_pubs[i - 1].payload, needle) != NULL) {
			return &s_pubs[i - 1];
		}
	}
	return NULL;
}

static void pump(unsigned ms)
{
	unsigned t;

	for (t = 0; t < ms; t += 5) {
		er_node_step(&s_node_a);
		er_node_step(&s_node_b);
		er_gateway_step(&s_gw);
		osal_task_delay_ms(5);
	}
}

/* Step until @p done() or @p ms elapsed. */
static bool pump_until(bool (*done)(void), unsigned ms)
{
	unsigned t;

	for (t = 0; t < ms; t += 5) {
		if (done()) {
			return true;
		}
		pump(5);
	}
	return done();
}

static void start_can(hq_can_t *can, hal_can_controller_t controller)
{
	hq_can_config_t config;

	TEST_ASSERT_EQUAL_INT(HAL_OK, hal_posix_can_bind(controller, BUS));
	hq_can_config_default(&config, controller);
	config.rx_poll_ms = 5;
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_init(can, &config));
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_start(can));
}

static void init_node_policy(er_node_t *node, hq_can_t *can, uint8_t id,
			     bool *level, uint32_t hb_timeout_ms,
			     hq_liveness_policy_t policy)
{
	er_node_config_t config = { 0 };

	config.can = can;
	config.node_id = id;
	config.read_level = read_level;
	config.read_level_context = level;
	config.active_level = true;
	config.heartbeat_timeout_ms = hb_timeout_ms;
	config.status_period_ms = 100;
	config.policy = policy;
	TEST_ASSERT_TRUE(er_node_init(node, &config));
}

static void init_node(er_node_t *node, hq_can_t *can, uint8_t id, bool *level,
		      uint32_t hb_timeout_ms)
{
	init_node_policy(node, can, id, level, hb_timeout_ms,
			 HQ_LIVENESS_POLICY_FAIL_SAFE);
}

static void init_gateway(uint32_t gm_timeout_ms)
{
	er_gateway_config_t config = { 0 };

	config.can = &s_can_gw;
	config.site_id = SITE;
	config.room_id = ROOM;
	config.device_id = DEV;
	config.publish = record;
	config.heartbeat_period_ms = 20;
	config.gm_timeout_ms = gm_timeout_ms;
	config.node_timeout_ms = 400;
	config.now_ms = offset_clock;
	TEST_ASSERT_TRUE(er_gateway_init(&s_gw, &config));
}

void setUp(void)
{
	memset(s_pubs, 0, sizeof(s_pubs));
	s_pub_count = 0;
	s_publish_fails = false;
	s_clock_offset = 0;
	s_level_a = false;
	s_level_b = false;
	start_can(&s_can_a, 0);
	start_can(&s_can_gw, 1);
	init_node(&s_node_a, &s_can_a, NODE_A, &s_level_a, 300);
	init_node(&s_node_b, &s_can_a, NODE_B, &s_level_b, 300);
}

void tearDown(void)
{
	er_gateway_deinit(&s_gw);
	er_node_deinit(&s_node_a);
	er_node_deinit(&s_node_b);
	(void)hq_can_deinit(&s_can_a);
	(void)hq_can_deinit(&s_can_gw);
	memset(&s_can_a, 0, sizeof(s_can_a));
	memset(&s_can_gw, 0, sizeof(s_can_gw));
}

static bool node_a_published(void)
{
	return find_pub(STATE_TOPIC(1), "\"state\":\"armed\"") != NULL;
}

static bool node_a_active(void)
{
	return find_pub(STATE_TOPIC(1), "\"state\":\"active\"") != NULL;
}

static bool node_a_solved_by_player(void)
{
	return find_pub(STATE_TOPIC(1), "\"solve_reason\":\"player\"") != NULL;
}

static bool node_a_failsafe(void)
{
	return find_pub(STATE_TOPIC(1), "\"failsafe\":true") != NULL;
}

/* ---- tests -------------------------------------------------------------- */

static void test_node_state_reaches_gateway_and_mqtt(void)
{
	const pub_t *state;

	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));

	state = find_pub(STATE_TOPIC(1), "\"state\":\"armed\"");
	TEST_ASSERT_NOT_NULL(state);
	/* The gateway asks for retain; whether the transport honours it is
	 * README finding 1. */
	TEST_ASSERT_TRUE_MESSAGE(state->retain, "gateway requests retain");
	TEST_ASSERT_NOT_NULL(strstr(state->payload, "\"entity\":\"puzzle\""));
	TEST_ASSERT_NOT_NULL(strstr(state->payload, "\"online\":true"));
	/* Both nodes are tracked. */
	TEST_ASSERT_NOT_NULL(find_pub(STATE_TOPIC(2), "\"state\":\"armed\""));
}

static void test_mqtt_command_changes_node_state(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));

	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(pump_until(node_a_active, 1000));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	/* The other node was not addressed. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&s_node_b.puzzle.base));

	/* The players solve it: the gateway publishes state and an event. */
	s_level_a = true;
	TEST_ASSERT_TRUE(pump_until(node_a_solved_by_player, 1000));
	TEST_ASSERT_NOT_NULL(find_pub(EVENT_TOPIC(1), "\"name\":\"solved\""));

	/* Game-master override and reset. */
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(2, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(2, "solve"),
						    "{}", 2));
	pump(200);
	TEST_ASSERT_NOT_NULL(
		find_pub(STATE_TOPIC(2), "\"solve_reason\":\"gm_override\""));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(2, "reset"),
						    "{}", 2));
	pump(200);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&s_node_b.puzzle.base));
}

static void test_unknown_or_foreign_messages_are_ignored(void)
{
	init_gateway(0);
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, CMD_TOPIC(1, "explode"), "{}", 2));
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, CMD_TOPIC(99, "start"), "{}", 2));
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, CMD_TOPIC(1, "start/extra"), "{}", 2));
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, "hq/v1/other/room/gw/puzzle/node1/cmd/start", "{}", 2));
	pump(100);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
}

static void test_heartbeat_loss_triggers_node_failsafe(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(pump_until(node_a_active, 1000));

	/* With the heartbeat flowing the node stays ACTIVE well past 300 ms. */
	pump(600);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	TEST_ASSERT_FALSE(s_node_a.failsafe_latched);

	/* The gateway stops stepping: no heartbeat, no status. */
	{
		unsigned t;

		for (t = 0; t < 800; t += 5) {
			er_node_step(&s_node_a);
			osal_task_delay_ms(5);
		}
	}
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_FAILSAFE,
			      hq_puzzle_get_solve_reason(&s_node_a.puzzle.base));
	TEST_ASSERT_TRUE(s_node_a.failsafe_latched);

	/* The gateway comes back: the failsafe is visible on MQTT. */
	TEST_ASSERT_TRUE(pump_until(node_a_failsafe, 1000));
}

static void test_inactive_node_never_times_out(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	/* No gateway steps = no heartbeat; the node is only ARMED. */
	{
		unsigned t;

		for (t = 0; t < 700; t += 5) {
			er_node_step(&s_node_a);
			osal_task_delay_ms(5);
		}
	}
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	TEST_ASSERT_FALSE(s_node_a.failsafe_latched);
}

static void test_gateway_forwards_heartbeat_only_with_game_master(void)
{
	init_gateway(200);
	pump(100);
	/* No MQTT game-master heartbeat yet: nothing on the bus. */
	TEST_ASSERT_FALSE(s_gw.heartbeat_sent);

	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(&s_gw, GM_TOPIC, "{}", 2));
	pump(60);
	TEST_ASSERT_TRUE(s_gw.heartbeat_sent);

	/* The game master goes silent: the CAN heartbeat stops. */
	pump(400);
	{
		uint8_t seq = s_gw.heartbeat_seq;

		pump(200);
		TEST_ASSERT_EQUAL_UINT8(seq, s_gw.heartbeat_seq);
	}
}

static void test_offline_node_is_reported(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	/* Only the gateway runs; node A falls silent. */
	{
		unsigned t;

		for (t = 0; t < 900; t += 5) {
			er_gateway_step(&s_gw);
			osal_task_delay_ms(5);
		}
	}
	TEST_ASSERT_NOT_NULL(find_pub(STATE_TOPIC(1), "\"online\":false"));
}

static void test_protocol_round_trip(void)
{
	hal_can_frame_t frame;
	er_status_t in = { 3, 1, 0x0102, ER_STATUS_FLAG_FAILSAFE };
	er_status_t out;
	er_command_t command;
	uint8_t seq;

	er_proto_encode_status(&frame, 7, &in);
	TEST_ASSERT_EQUAL_UINT8(7, er_proto_decode_status(&frame, &out));
	TEST_ASSERT_EQUAL_UINT8(in.state, out.state);
	TEST_ASSERT_EQUAL_UINT16(in.attempts, out.attempts);
	TEST_ASSERT_EQUAL_UINT8(in.flags, out.flags);

	er_proto_encode_command(&frame, 7, ER_CMD_SOLVE);
	TEST_ASSERT_TRUE(er_proto_decode_command(&frame, 7, &command));
	TEST_ASSERT_EQUAL_INT(ER_CMD_SOLVE, command);
	TEST_ASSERT_FALSE(er_proto_decode_command(&frame, 8, &command));
	frame.data[0] = 9;
	TEST_ASSERT_FALSE(er_proto_decode_command(&frame, 7, &command));

	er_proto_encode_heartbeat(&frame, 42);
	TEST_ASSERT_TRUE(er_proto_decode_heartbeat(&frame, &seq));
	TEST_ASSERT_EQUAL_UINT8(42, seq);
	frame.extended = true;
	TEST_ASSERT_FALSE(er_proto_decode_heartbeat(&frame, &seq));
}


static unsigned count_pubs(const char *topic, const char *needle)
{
	unsigned i, n = 0;

	for (i = 0; i < s_pub_count; i++) {
		if (strcmp(s_pubs[i].topic, topic) == 0 &&
		    strstr(s_pubs[i].payload, needle) != NULL) {
			n++;
		}
	}
	return n;
}

static void test_fail_secure_keeps_the_lock_closed(void)
{
	er_node_deinit(&s_node_a);
	init_node_policy(&s_node_a, &s_can_a, NODE_A, &s_level_a, 300,
			 HQ_LIVENESS_POLICY_FAIL_SECURE);
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(pump_until(node_a_active, 1000));
	{
		unsigned t;

		for (t = 0; t < 800; t += 5) {
			er_node_step(&s_node_a);
			osal_task_delay_ms(5);
		}
	}
	/* Heartbeat lost, but fail-secure: still ACTIVE (locked), reported. */
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	TEST_ASSERT_TRUE(s_node_a.failsafe_latched);
}

static void test_commands_are_applied_in_arrival_order(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	/* start then stop within one step: the node must end ARMED. */
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "stop"),
						    "{}", 2));
	osal_task_delay_ms(50); /* both frames are queued before the next step */
	pump(200);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
}

static void test_topic_parsing_is_strict(void)
{
	init_gateway(0);
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, CMD_TOPIC(+1, "start"), "{}", 2));
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, CMD_TOPIC(01, "start"), "{}", 2));
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(
		&s_gw, CMD_TOPIC(4294967297, "start"), "{}", 2));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
}

static void test_failed_publish_is_retried_with_online_and_events(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(pump_until(node_a_active, 1000));

	/* Broker down while the node solves and then goes silent. */
	s_publish_fails = true;
	s_level_a = true;
	pump(200);
	{
		unsigned t;

		for (t = 0; t < 900; t += 5) {
			er_gateway_step(&s_gw);
			osal_task_delay_ms(5);
		}
	}
	s_publish_fails = false;
	/* Back up: the solved state, the offline flag and the event arrive. */
	pump(100);
	TEST_ASSERT_NOT_NULL(find_pub(STATE_TOPIC(1), "\"online\":false"));
	TEST_ASSERT_EQUAL_UINT(1, count_pubs(EVENT_TOPIC(1), "\"name\":\"solved\""));
}

static void test_clock_wrap_gives_no_false_offline(void)
{
	/* The 32-bit clock wraps about 2 s into the test. */
	s_clock_offset = 0xFFFFF800u;
	init_gateway(0);
	pump(4000);
	TEST_ASSERT_NULL(find_pub(STATE_TOPIC(1), "\"online\":false"));
	TEST_ASSERT_NOT_NULL(find_pub(STATE_TOPIC(1), "\"online\":true"));
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_protocol_round_trip);
	RUN_TEST(test_node_state_reaches_gateway_and_mqtt);
	RUN_TEST(test_mqtt_command_changes_node_state);
	RUN_TEST(test_unknown_or_foreign_messages_are_ignored);
	RUN_TEST(test_heartbeat_loss_triggers_node_failsafe);
	RUN_TEST(test_inactive_node_never_times_out);
	RUN_TEST(test_gateway_forwards_heartbeat_only_with_game_master);
	RUN_TEST(test_offline_node_is_reported);
	RUN_TEST(test_fail_secure_keeps_the_lock_closed);
	RUN_TEST(test_commands_are_applied_in_arrival_order);
	RUN_TEST(test_topic_parsing_is_strict);
	RUN_TEST(test_failed_publish_is_retried_with_online_and_events);
	RUN_TEST(test_clock_wrap_gives_no_false_offline);
	return UNITY_END();
}
