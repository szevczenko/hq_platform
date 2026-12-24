/*
 * Escape-room reference, end to end on the in-process virtual CAN bus.
 *
 * A gateway (controller 1) and two puzzle nodes share one virtual bus. Node A
 * is the real node (er_node: CANopenNode with the node object dictionary);
 * node B is a small CANopen stand-in (boot-up, NMT start, TPDO1/RPDO1) because
 * the object dictionary is global and a process holds one CANopenNode
 * instance; on hardware each node is its own MCU. Both use the hq_can instance
 * of controller 0 (the HAL has two controllers; consumers and transmit are per
 * instance, so this is legal). MQTT is replaced by a recording publish function and by
 * direct calls of er_gateway_on_mqtt_message(). The tests cover:
 *   - a node's state reaches the gateway and is published,
 *   - a command received over MQTT changes the node state,
 *   - the loss of the game-master heartbeat triggers the node's fail-safe.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "er_gateway.h"
#include "er_node.h"
#include "hal_posix_can.h"
#include "OD.h"
#include "integration_stub.h"
#include "unity.h"

#define BUS "loop:escape_room"
#define NODE_A 1u
#define NODE_B 2u
#define SITE "s"
#define ROOM "r"
#define DEV "gw"
#define NODE_PREFIX "puzzle"
#define NODE_A_VENDOR 0x11111111u
#define NODE_A_PRODUCT 0x12345678u
#define NODE_A_REVISION 0x00000102u
#define NODE_A_SERIAL 0x1234abcdu
#define NODE_B_VENDOR 0x22222222u
#define NODE_B_PRODUCT 0x87654321u
#define NODE_B_REVISION 0x00000203u
#define NODE_B_SERIAL 0x89abcdefu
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
static er_node_t s_node_a;

/* CANopen stand-in for the second node: same wire behaviour as er_node. */
typedef struct fake_node {
	hq_puzzle_gpio_input_t puzzle;
	char id[8];
	hq_can_t *can;
	uint8_t node_id;
	atomic_bool operational;
	atomic_uint cmd_head, cmd_tail;
	atomic_uint sdo_requests;
	uint8_t cmds[16];
	uint32_t last_status_ms;
	uint32_t identity[5];
	bool bootup_sent;
	bool sdo_respond;
	hq_can_consumer_t consumer;
} fake_node_t;
static fake_node_t s_node_b;
static er_gateway_t s_gw;
static bool s_level_a, s_level_b;
static bool s_publish_fails;
static uint32_t s_clock_offset;
static uint16_t s_sdo_timeout_ms;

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

static bool read_level(void *context);

static void fake_on_frame(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	fake_node_t *n = user;

	(void)can;
	if (frame->id == ER_ID_NMT && frame->len >= 2 &&
	    frame->data[0] == ER_NMT_CMD_START &&
	    (frame->data[1] == 0 || frame->data[1] == n->node_id)) {
		atomic_store(&n->operational, true);
	} else if (frame->id == ER_ID_NODE_COMMAND_BASE + n->node_id &&
		   frame->len >= 1 && atomic_load(&n->operational)) {
		unsigned head = atomic_load(&n->cmd_head);

		n->cmds[head % 16u] = frame->data[0];
		atomic_store(&n->cmd_head, head + 1u);
	} else if (frame->id == 0x600u + n->node_id && frame->len == 8u &&
		   frame->data[0] == 0x40u && frame->data[1] == 0x18u &&
		   frame->data[2] == 0x10u && frame->data[3] >= 1u &&
		   frame->data[3] <= 4u) {
		uint8_t subindex = frame->data[3];
		uint32_t value = n->identity[subindex];
		hal_can_frame_t response = { 0 };

		atomic_fetch_add(&n->sdo_requests, 1u);
		if (!n->sdo_respond) {
			return;
		}
		response.id = 0x580u + n->node_id;
		response.len = 8u;
		response.data[0] = 0x43u;
		response.data[1] = 0x18u;
		response.data[2] = 0x10u;
		response.data[3] = subindex;
		response.data[4] = (uint8_t)value;
		response.data[5] = (uint8_t)(value >> 8);
		response.data[6] = (uint8_t)(value >> 16);
		response.data[7] = (uint8_t)(value >> 24);
		(void)hq_can_send(can, &response, 0u);
	}
}

static void fake_node_init(fake_node_t *n, hq_can_t *can, uint8_t node_id,
			   bool *level)
{
	hq_puzzle_gpio_input_config_t input = { 0 };
	hal_can_filter_t filter = { .id = 0, .mask = 0, .extended = false };

	memset(n, 0, sizeof(*n));
	n->can = can;
	n->node_id = node_id;
	atomic_init(&n->operational, false);
	atomic_init(&n->cmd_head, 0);
	atomic_init(&n->cmd_tail, 0);
	atomic_init(&n->sdo_requests, 0);
	n->identity[1] = NODE_B_VENDOR;
	n->identity[2] = NODE_B_PRODUCT;
	n->identity[3] = NODE_B_REVISION;
	n->identity[4] = NODE_B_SERIAL;
	n->sdo_respond = true;
	snprintf(n->id, sizeof(n->id), "node%u", (unsigned)node_id);
	input.id = n->id;
	input.read_level = read_level;
	input.context = level;
	input.active_level = true;
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_OK, hq_puzzle_gpio_input_init(&n->puzzle, &input));
	{
		hq_puzzle_config_t puzzle_config;

		hq_puzzle_config_defaults(&puzzle_config);
		TEST_ASSERT_EQUAL_INT(
			HQ_PUZZLE_OK,
			hq_puzzle_apply_config(&n->puzzle.base, &puzzle_config));
	}
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(can, &filter, fake_on_frame, n,
					       &n->consumer));
}

static void fake_node_step(fake_node_t *n)
{
	hal_can_frame_t frame;
	er_status_t status;
	unsigned command = 0;
	unsigned applied = 0;
	uint32_t now = osal_task_get_time_ms();

	if (!n->bootup_sent) {
		memset(&frame, 0, sizeof(frame));
		frame.id = ER_ID_HEARTBEAT_BASE + n->node_id;
		frame.len = 1;
		frame.data[0] = ER_NMT_BOOTUP;
		n->bootup_sent = hq_can_send(n->can, &frame, 20) == HQ_CAN_OK;
	}
	while (atomic_load(&n->cmd_tail) != atomic_load(&n->cmd_head)) {
		unsigned tail = atomic_load(&n->cmd_tail);

		command = n->cmds[tail % 16u];
		atomic_store(&n->cmd_tail, tail + 1u);
		applied++;
		if (command == ER_CMD_START) {
			(void)hq_puzzle_start(&n->puzzle.base);
		} else if (command == ER_CMD_STOP) {
			(void)hq_puzzle_stop(&n->puzzle.base);
		} else if (command == ER_CMD_RESET) {
			(void)hq_puzzle_reset(&n->puzzle.base);
		} else if (command == ER_CMD_SOLVE) {
			(void)hq_puzzle_solve(&n->puzzle.base,
					      HQ_PUZZLE_SOLVE_GM_OVERRIDE);
		}
	}
	(void)hq_puzzle_gpio_input_sample(&n->puzzle);
	if (atomic_load(&n->operational) &&
	    (applied != 0 || (uint32_t)(now - n->last_status_ms) >= 50u)) {
		status.state = (uint8_t)hq_puzzle_get_state(&n->puzzle.base);
		status.solve_reason =
			(uint8_t)hq_puzzle_get_solve_reason(&n->puzzle.base);
		status.attempts = hq_puzzle_get_attempts(&n->puzzle.base);
		status.flags = 0;
		er_proto_encode_status(&frame, n->node_id, &status);
		(void)hq_can_send(n->can, &frame, 20);
		n->last_status_ms = now;
	}
}

static void fake_node_deinit(fake_node_t *n)
{
	(void)hq_can_unsubscribe(n->can, n->consumer);
	hq_puzzle_gpio_input_deinit(&n->puzzle);
}

static void pump(unsigned ms)
{
	unsigned t;

	for (t = 0; t < ms; t += 5) {
		er_node_step(&s_node_a);
		fake_node_step(&s_node_b);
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
	OD_PERSIST_COMM.x1018_identity.highestSub_indexSupported = 4u;
	OD_PERSIST_COMM.x1018_identity.vendor_ID = NODE_A_VENDOR;
	OD_PERSIST_COMM.x1018_identity.productCode = NODE_A_PRODUCT;
	OD_PERSIST_COMM.x1018_identity.revisionNumber = NODE_A_REVISION;
	OD_PERSIST_COMM.x1018_identity.serialNumber = NODE_A_SERIAL;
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
	config.node_device_prefix = NODE_PREFIX;
	config.publish = record;
	config.heartbeat_period_ms = 20;
	config.sdo_timeout_ms = s_sdo_timeout_ms;
	config.gm_timeout_ms = gm_timeout_ms;
	config.node_timeout_ms = 400;
	config.now_ms = offset_clock;
	TEST_ASSERT_TRUE(er_gateway_init(&s_gw, &config));
}

void setUp(void)
{
	integration_stub_reset();
	memset(s_pubs, 0, sizeof(s_pubs));
	s_pub_count = 0;
	s_publish_fails = false;
	s_clock_offset = 0;
	s_sdo_timeout_ms = 20u;
	s_level_a = false;
	s_level_b = false;
	start_can(&s_can_a, 0);
	start_can(&s_can_gw, 1);
	init_node(&s_node_a, &s_can_a, NODE_A, &s_level_a, 300);
	fake_node_init(&s_node_b, &s_can_a, NODE_B, &s_level_b);
}

void tearDown(void)
{
	er_gateway_deinit(&s_gw);
	er_node_deinit(&s_node_a);
	fake_node_deinit(&s_node_b);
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

static bool nodes_identified(void)
{
	return s_gw.nodes[NODE_A].ident_state == ER_GATEWAY_IDENT_READY &&
	       s_gw.nodes[NODE_B].ident_state == ER_GATEWAY_IDENT_READY;
}

static bool identification_timeout_settled(void)
{
	return s_gw.nodes[NODE_A].ident_state == ER_GATEWAY_IDENT_READY &&
	       s_gw.nodes[NODE_B].ident_state == ER_GATEWAY_IDENT_FAILED;
}

/* ---- tests -------------------------------------------------------------- */

static void test_bootup_identifies_two_nodes(void)
{
	const er_gateway_node_t *a;
	const er_gateway_node_t *b;

	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(nodes_identified, 1000));
	a = &s_gw.nodes[NODE_A];
	b = &s_gw.nodes[NODE_B];

	TEST_ASSERT_EQUAL_UINT(NODE_A, a->node_id);
	TEST_ASSERT_EQUAL_UINT32(NODE_A_VENDOR, a->vendor_id);
	TEST_ASSERT_EQUAL_UINT32(NODE_A_PRODUCT, a->product_code);
	TEST_ASSERT_EQUAL_UINT32(NODE_A_REVISION, a->revision);
	TEST_ASSERT_EQUAL_UINT32(NODE_A_SERIAL, a->serial);
	TEST_ASSERT_EQUAL_STRING("puzzle-1234abcd", a->device_id);

	TEST_ASSERT_EQUAL_UINT(NODE_B, b->node_id);
	TEST_ASSERT_EQUAL_UINT32(NODE_B_VENDOR, b->vendor_id);
	TEST_ASSERT_EQUAL_UINT32(NODE_B_PRODUCT, b->product_code);
	TEST_ASSERT_EQUAL_UINT32(NODE_B_REVISION, b->revision);
	TEST_ASSERT_EQUAL_UINT32(NODE_B_SERIAL, b->serial);
	TEST_ASSERT_EQUAL_STRING("puzzle-89abcdef", b->device_id);
}

static void test_identification_timeout_is_retried_then_failed(void)
{
	s_node_b.sdo_respond = false;
	s_sdo_timeout_ms = 10u;
	init_gateway(0);

	TEST_ASSERT_TRUE(pump_until(identification_timeout_settled, 500));
	TEST_ASSERT_EQUAL_UINT(ER_GATEWAY_IDENT_READY,
			       s_gw.nodes[NODE_A].ident_state);
	TEST_ASSERT_EQUAL_UINT(ER_GATEWAY_IDENT_FAILED,
			       s_gw.nodes[NODE_B].ident_state);
	TEST_ASSERT_EQUAL_UINT(2u, s_gw.nodes[NODE_B].ident_retries);
	TEST_ASSERT_EQUAL_UINT(3u, atomic_load(&s_node_b.sdo_requests));
	TEST_ASSERT_EQUAL_STRING("", s_gw.nodes[NODE_B].device_id);
}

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
	/* Both nodes are tracked (B's first frame may trail A's). */
	pump(300);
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
#if ER_GATEWAY_WITH_CHILDREN
	TEST_ASSERT_EQUAL_UINT(0u, hq_integration_stub.heartbeat_registrations);
#endif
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
	/* No controller heartbeat yet: nothing on the bus. */
	TEST_ASSERT_FALSE(s_gw.heartbeat_sent);

#if ER_GATEWAY_WITH_CHILDREN
	TEST_ASSERT_EQUAL_UINT(1u, hq_integration_stub.heartbeat_registrations);
	integration_stub_deliver_heartbeat(1u);
#else
	TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(&s_gw, GM_TOPIC, "{}", 2));
#endif
	pump(60);
	TEST_ASSERT_TRUE(s_gw.heartbeat_sent);
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	TEST_ASSERT_TRUE(pump_until(node_a_active, 1000));

	/* The controller goes silent: forwarding stops and the node times out. */
	pump(400);
	{
		uint32_t last = s_gw.last_heartbeat_ms;

		pump(200);
		TEST_ASSERT_EQUAL_UINT32(last, s_gw.last_heartbeat_ms);
#if ER_GATEWAY_WITH_CHILDREN
		{
			uint32_t last_gm = atomic_load(&s_gw.last_gm_ms);

			TEST_ASSERT_FALSE(er_gateway_on_mqtt_message(&s_gw, GM_TOPIC,
								    "{}", 2));
			TEST_ASSERT_EQUAL_UINT32(last_gm,
						 atomic_load(&s_gw.last_gm_ms));
			pump(60);
			TEST_ASSERT_EQUAL_UINT32(last, s_gw.last_heartbeat_ms);
		}
#endif
	}
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_SOLVED,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_SOLVE_FAILSAFE,
			      hq_puzzle_get_solve_reason(&s_node_a.puzzle.base));
	TEST_ASSERT_TRUE(s_node_a.failsafe_latched);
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
	uint8_t node_id;
	uint8_t nmt_state;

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

	/* The game-master heartbeat is the CANopen heartbeat of ER_GM_NODE_ID. */
	er_proto_encode_heartbeat(&frame);
	TEST_ASSERT_EQUAL_UINT32(0x700u + ER_GM_NODE_ID, frame.id);
	TEST_ASSERT_EQUAL_UINT8(ER_NMT_OPERATIONAL, frame.data[0]);
	TEST_ASSERT_TRUE(er_proto_decode_heartbeat(&frame));
	frame.extended = true;
	TEST_ASSERT_FALSE(er_proto_decode_heartbeat(&frame));

	/* NMT start and a node's boot-up. */
	er_proto_encode_nmt(&frame, ER_NMT_CMD_START, 5);
	TEST_ASSERT_EQUAL_UINT32(0u, frame.id);
	TEST_ASSERT_EQUAL_UINT8(5, frame.data[1]);
	memset(&frame, 0, sizeof(frame));
	frame.id = 0x700u + 5u;
	frame.len = 1;
	TEST_ASSERT_TRUE(er_proto_decode_node_heartbeat(&frame, &node_id, &nmt_state));
	TEST_ASSERT_EQUAL_UINT8(5, node_id);
	TEST_ASSERT_EQUAL_UINT8(ER_NMT_BOOTUP, nmt_state);
	frame.id = 0x700u + ER_GM_NODE_ID; /* not a puzzle node */
	TEST_ASSERT_FALSE(er_proto_decode_node_heartbeat(&frame, &node_id, &nmt_state));
}


/* ---- CANopen conformance of the node (raw master on the gateway side) ---- */

#define CAP_MAX 64
static hal_can_frame_t s_cap[CAP_MAX];
static atomic_uint s_cap_count;

static void cap_on_frame(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	unsigned n = atomic_load(&s_cap_count);

	(void)can;
	(void)user;
	if (n < CAP_MAX) {
		s_cap[n] = *frame;
		atomic_store(&s_cap_count, n + 1u);
	}
}

static hq_can_consumer_t start_capture(void)
{
	hal_can_filter_t any = { .id = 0, .mask = 0, .extended = false };
	hq_can_consumer_t consumer;

	atomic_store(&s_cap_count, 0u);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK,
			      hq_can_subscribe(&s_can_gw, &any, cap_on_frame, NULL,
					       &consumer));
	return consumer;
}

/* Number of captured frames with @p id whose first data byte is @p byte0
 * (byte0 < 0: any). */
static unsigned cap_count(uint32_t id, int byte0)
{
	unsigned n = 0;

	for (unsigned i = 0; i < atomic_load(&s_cap_count); i++) {
		if (s_cap[i].id == id &&
		    (byte0 < 0 || (s_cap[i].len > 0 && s_cap[i].data[0] == byte0))) {
			n++;
		}
	}
	return n;
}

static void send_raw(uint32_t id, const uint8_t *data, uint8_t len)
{
	hal_can_frame_t frame = { 0 };

	frame.id = id;
	frame.len = len;
	memcpy(frame.data, data, len);
	TEST_ASSERT_EQUAL_INT(HQ_CAN_OK, hq_can_send(&s_can_gw, &frame, 20));
}

static void pump_node_only(unsigned ms)
{
	for (unsigned t = 0; t < ms; t += 5) {
		er_node_step(&s_node_a);
		osal_task_delay_ms(5);
	}
}

static void test_node_boots_preoperational_and_waits_for_nmt_start(void)
{
	static const uint8_t start[2] = { ER_NMT_CMD_START, NODE_A };
	hq_can_consumer_t consumer = start_capture();

	pump_node_only(700);
	/* Boot-up message, then pre-operational heartbeats; no TPDO yet. */
	TEST_ASSERT_EQUAL_UINT(1, cap_count(0x700u + NODE_A, ER_NMT_BOOTUP));
	TEST_ASSERT_TRUE(cap_count(0x700u + NODE_A, ER_NMT_PRE_OPERATIONAL) >= 1);
	TEST_ASSERT_EQUAL_UINT(0, cap_count(0x180u + NODE_A, -1));

	/* RPDO1 is not accepted before NMT start. */
	{
		const uint8_t cmd[1] = { ER_CMD_START };

		send_raw(0x200u + NODE_A, cmd, 1);
		pump_node_only(50);
		TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ARMED,
				      hq_puzzle_get_state(&s_node_a.puzzle.base));
	}

	send_raw(ER_ID_NMT, start, 2);
	pump_node_only(300);
	TEST_ASSERT_TRUE(cap_count(0x700u + NODE_A, ER_NMT_OPERATIONAL) >= 1);
	TEST_ASSERT_TRUE(cap_count(0x180u + NODE_A, -1) >= 1); /* TPDO1 */
	(void)hq_can_unsubscribe(&s_can_gw, consumer);
}

static void test_sdo_reads_and_writes_a_node_parameter(void)
{
	/* Expedited upload of 0x2000:0 (liveness timeout, 300 ms in these tests). */
	static const uint8_t upload[8] = { 0x40, 0x00, 0x20, 0x00, 0, 0, 0, 0 };
	/* Expedited download of 0x1017:0 (heartbeat producer time) = 100 ms. */
	static const uint8_t download[8] = { 0x2B, 0x17, 0x10, 0x00, 100, 0, 0, 0 };
	hq_can_consumer_t consumer = start_capture();
	unsigned i;
	bool found = false;

	pump_node_only(100);
	send_raw(0x600u + NODE_A, upload, 8);
	pump_node_only(50);
	for (i = 0; i < atomic_load(&s_cap_count); i++) {
		if (s_cap[i].id == 0x580u + NODE_A) {
			TEST_ASSERT_EQUAL_HEX8(0x43, s_cap[i].data[0]); /* 4 bytes */
			TEST_ASSERT_EQUAL_UINT32(300u,
						 (uint32_t)(s_cap[i].data[4] |
							    (s_cap[i].data[5] << 8)));
			found = true;
		}
	}
	TEST_ASSERT_TRUE(found);

	atomic_store(&s_cap_count, 0u);
	send_raw(0x600u + NODE_A, download, 8);
	pump_node_only(50);
	found = false;
	for (i = 0; i < atomic_load(&s_cap_count); i++) {
		if (s_cap[i].id == 0x580u + NODE_A) {
			TEST_ASSERT_EQUAL_HEX8(0x60, s_cap[i].data[0]); /* ack */
			found = true;
		}
	}
	TEST_ASSERT_TRUE(found);
	(void)hq_can_unsubscribe(&s_can_gw, consumer);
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

static void test_commands_are_applied_in_order_across_steps(void)
{
	init_gateway(0);
	TEST_ASSERT_TRUE(pump_until(node_a_published, 1000));
	/* One RPDO has a single receive slot, so commands closer together than
	 * a node step can coalesce (documented); across steps they apply in
	 * order: start -> ACTIVE, then stop -> ARMED. */
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "start"),
						    "{}", 2));
	pump(200);
	TEST_ASSERT_EQUAL_INT(HQ_PUZZLE_STATE_ACTIVE,
			      hq_puzzle_get_state(&s_node_a.puzzle.base));
	TEST_ASSERT_TRUE(er_gateway_on_mqtt_message(&s_gw, CMD_TOPIC(1, "stop"),
						    "{}", 2));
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
	/* Back up: the solved state, the offline flag and the event arrive. The
	 * gateway steps alone first: a node stepped at the same time sends a
	 * fresh status at once and would win the race against the retry. */
	er_gateway_step(&s_gw);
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
	RUN_TEST(test_node_boots_preoperational_and_waits_for_nmt_start);
	RUN_TEST(test_sdo_reads_and_writes_a_node_parameter);
	RUN_TEST(test_bootup_identifies_two_nodes);
	RUN_TEST(test_identification_timeout_is_retried_then_failed);
	RUN_TEST(test_node_state_reaches_gateway_and_mqtt);
	RUN_TEST(test_mqtt_command_changes_node_state);
	RUN_TEST(test_unknown_or_foreign_messages_are_ignored);
	RUN_TEST(test_heartbeat_loss_triggers_node_failsafe);
	RUN_TEST(test_inactive_node_never_times_out);
	RUN_TEST(test_gateway_forwards_heartbeat_only_with_game_master);
	RUN_TEST(test_offline_node_is_reported);
	RUN_TEST(test_fail_secure_keeps_the_lock_closed);
	RUN_TEST(test_commands_are_applied_in_order_across_steps);
	RUN_TEST(test_topic_parsing_is_strict);
	RUN_TEST(test_failed_publish_is_retried_with_online_and_events);
	RUN_TEST(test_clock_wrap_gives_no_false_offline);
	return UNITY_END();
}
