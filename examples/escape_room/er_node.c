#include "er_node.h"

#include <stdio.h>
#include <string.h>

#include "osal_task.h"

#define ER_NODE_DEFAULT_STATUS_PERIOD_MS 1000u
#define ER_NODE_TX_TIMEOUT_MS 20u

static uint32_t osal_now_ms(void *context)
{
	(void)context;
	return osal_task_get_time_ms();
}

static uint32_t node_now(const er_node_t *node)
{
	return node->clock.now_ms(node->clock.context);
}

static void on_command_frame(hq_can_t *can, const hal_can_frame_t *frame,
			     void *user)
{
	er_node_t *node = user;
	er_command_t command;

	(void)can;
	if (er_proto_decode_command(frame, node->config.node_id, &command)) {
		unsigned head = atomic_load(&node->cmd_head);
		unsigned tail = atomic_load(&node->cmd_tail);

		/* Full: drop the newest; the sender may repeat it. */
		if (head - tail < ER_NODE_CMD_RING) {
			node->cmd_ring[head % ER_NODE_CMD_RING] =
				(uint8_t)command;
			atomic_store(&node->cmd_head, head + 1u);
		}
	}
}

static void on_heartbeat_frame(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user)
{
	er_node_t *node = user;

	(void)can;
	if (er_proto_decode_heartbeat(frame, NULL)) {
		atomic_store(&node->heartbeat_seen, true);
	}
}

/* Runs inside hq_liveness_poll(), i.e. inside er_node_step(). */
static void on_liveness_timeout(hq_liveness_t *liveness, hq_liveness_policy_t policy,
			      void *user)
{
	er_node_t *node = user;

	(void)liveness;
	if (policy == HQ_LIVENESS_POLICY_FAIL_SECURE) {
		/* Keep the secure (locked) state; only report the loss. */
		node->failsafe_latched = true;
		return;
	}
	if (hq_puzzle_on_failsafe(&node->puzzle.base,
				  HQ_PUZZLE_SOLVE_FAILSAFE) == HQ_PUZZLE_OK) {
		node->failsafe_latched = true;
	}
}

bool er_node_init(er_node_t *node, const er_node_config_t *config)
{
	hq_puzzle_gpio_input_config_t input;
	hq_liveness_config_t liveness;
	hq_puzzle_config_t puzzle_config;
	hal_can_filter_t filter;

	if (node == NULL || config == NULL || config->can == NULL ||
	    config->read_level == NULL || config->node_id == 0 ||
	    config->node_id > ER_NODE_ID_MAX) {
		return false;
	}

	memset(node, 0, sizeof(*node));
	node->config = *config;
	node->command_consumer = HQ_CAN_CONSUMER_INVALID;
	node->heartbeat_consumer = HQ_CAN_CONSUMER_INVALID;
	node->clock.now_ms = config->now_ms != NULL ? config->now_ms :
						      osal_now_ms;
	node->clock.context = config->now_ms_context;
	if (node->config.status_period_ms == 0) {
		node->config.status_period_ms =
			ER_NODE_DEFAULT_STATUS_PERIOD_MS;
	}
	atomic_init(&node->cmd_head, 0);
	atomic_init(&node->cmd_tail, 0);
	atomic_init(&node->heartbeat_seen, false);

	memset(&input, 0, sizeof(input));
	(void)snprintf(node->puzzle_id, sizeof(node->puzzle_id), "node%u",
		       (unsigned)config->node_id);
	input.id = node->puzzle_id;
	input.read_level = config->read_level;
	input.context = config->read_level_context;
	input.active_level = config->active_level;
	if (hq_puzzle_gpio_input_init(&node->puzzle, &input) !=
	    HQ_PUZZLE_OK) {
		return false;
	}
	hq_puzzle_config_defaults(&puzzle_config);
	puzzle_config.failsafe = config->policy == HQ_LIVENESS_POLICY_FAIL_SECURE ?
					 HQ_PUZZLE_FAILSAFE_FAIL_SECURE :
					 HQ_PUZZLE_FAILSAFE_FAIL_SAFE;
	if (hq_puzzle_apply_config(&node->puzzle.base, &puzzle_config) !=
	    HQ_PUZZLE_OK) {
		goto fail_puzzle;
	}

	memset(&liveness, 0, sizeof(liveness));
	liveness.clock = &node->clock;
	liveness.timeout_ms = config->heartbeat_timeout_ms;
	liveness.policy = config->policy;
	liveness.on_timeout = on_liveness_timeout;
	liveness.on_timeout_user_data = node;
	if (hq_liveness_init(&node->liveness, &liveness) != HQ_LIVENESS_OK) {
		goto fail_puzzle;
	}

	filter.extended = false;
	filter.id = ER_ID_NODE_COMMAND_BASE + config->node_id;
	filter.mask = 0x7ffu;
	if (hq_can_subscribe(config->can, &filter, on_command_frame, node,
			     &node->command_consumer) != HQ_CAN_OK) {
		goto fail_liveness;
	}
	filter.id = ER_ID_GM_HEARTBEAT;
	if (hq_can_subscribe(config->can, &filter, on_heartbeat_frame, node,
			     &node->heartbeat_consumer) != HQ_CAN_OK) {
		goto fail_command;
	}

	node->initialized = true;
	return true;

fail_command:
	(void)hq_can_unsubscribe(config->can, node->command_consumer);
fail_liveness:
	hq_liveness_deinit(&node->liveness);
fail_puzzle:
	hq_puzzle_gpio_input_deinit(&node->puzzle);
	return false;
}

void er_node_deinit(er_node_t *node)
{
	if (node == NULL || !node->initialized) {
		return;
	}
	(void)hq_can_unsubscribe(node->config.can, node->heartbeat_consumer);
	(void)hq_can_unsubscribe(node->config.can, node->command_consumer);
	hq_liveness_deinit(&node->liveness);
	hq_puzzle_gpio_input_deinit(&node->puzzle);
	node->initialized = false;
}

void er_node_get_status(const er_node_t *node, er_status_t *status)
{
	const hq_puzzle_t *puzzle = &node->puzzle.base;

	status->state = (uint8_t)hq_puzzle_get_state(puzzle);
	status->solve_reason = (uint8_t)hq_puzzle_get_solve_reason(puzzle);
	status->attempts = hq_puzzle_get_attempts(puzzle);
	status->flags = node->failsafe_latched ? ER_STATUS_FLAG_FAILSAFE : 0u;
}

static void apply_command(er_node_t *node, er_command_t command)
{
	hq_puzzle_t *puzzle = &node->puzzle.base;

	switch (command) {
	case ER_CMD_START:
		(void)hq_puzzle_start(puzzle);
		break;
	case ER_CMD_STOP:
		(void)hq_puzzle_stop(puzzle);
		break;
	case ER_CMD_RESET:
		(void)hq_puzzle_reset(puzzle);
		node->failsafe_latched = false;
		break;
	case ER_CMD_SOLVE:
		(void)hq_puzzle_solve(puzzle, HQ_PUZZLE_SOLVE_GM_OVERRIDE);
		break;
	}
}

static bool status_equal(const er_status_t *a, const er_status_t *b)
{
	return a->state == b->state && a->solve_reason == b->solve_reason &&
	       a->attempts == b->attempts && a->flags == b->flags;
}

static void send_status(er_node_t *node, const er_status_t *status,
			uint32_t now)
{
	hal_can_frame_t frame;

	er_proto_encode_status(&frame, node->config.node_id, status);
	/* A full queue is not an error here: the next period sends it again. */
	if (hq_can_send(node->config.can, &frame, ER_NODE_TX_TIMEOUT_MS) ==
	    HQ_CAN_OK) {
		node->last_status = *status;
		node->status_sent = true;
		node->last_status_ms = now;
	}
}

void er_node_step(er_node_t *node)
{
	er_status_t status;
	uint32_t now;
	unsigned head;
	unsigned tail;


	if (node == NULL || !node->initialized) {
		return;
	}
	now = node_now(node);

	head = atomic_load(&node->cmd_head);
	tail = atomic_load(&node->cmd_tail);
	while (tail != head) {
		apply_command(node,
			      (er_command_t)node->cmd_ring[tail % ER_NODE_CMD_RING]);
		tail++;
		atomic_store(&node->cmd_tail, tail);
	}

	(void)hq_puzzle_gpio_input_sample(&node->puzzle);

	if (atomic_exchange(&node->heartbeat_seen, false)) {
		(void)hq_liveness_heartbeat(&node->liveness);
	}
	if (hq_puzzle_get_state(&node->puzzle.base) == HQ_PUZZLE_STATE_ACTIVE) {
		(void)hq_liveness_poll(&node->liveness);
	} else {
		/* Not supervised: keep the timeout period from running. */
		(void)hq_liveness_reset(&node->liveness);
	}

	er_node_get_status(node, &status);
	if (!node->status_sent ||
	    !status_equal(&status, &node->last_status) ||
	    (uint32_t)(now - node->last_status_ms) >=
		    node->config.status_period_ms) {
		send_status(node, &status, now);
	}
}
