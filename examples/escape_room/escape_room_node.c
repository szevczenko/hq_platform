/*
 * Escape-room puzzle node (POSIX reference).
 *
 * One GPIO-input puzzle supervised by the game-master heartbeat, on CAN.
 * The "GPIO" is a flag the operator sets from the terminal.
 *
 * Environment:
 *   ER_CAN_IFACE    CAN interface, default "vcan0" ("loop:<name>" is an
 *                   in-process bus and only reaches this process)
 *   ER_NODE_ID      1..31, default 1
 *   ER_HB_TIMEOUT_MS  game-master heartbeat timeout while ACTIVE, default 3000
 *   ER_RUN_SECONDS  exit after this many seconds, 0 (default): run until EOF
 *                   on stdin or a signal
 *
 * Terminal: "s" = the players solve the puzzle (input goes active),
 *           "c" = input inactive, "q" = quit.
 */

#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "er_node.h"
#include "hal_posix_can.h"
#include "hq_puzzle.h"
#include "osal_task.h"

#define LOOP_PERIOD_MS 10

static volatile sig_atomic_t s_stop;
static atomic_bool s_input_level;

static void on_signal(int sig)
{
	(void)sig;
	s_stop = 1;
}

static bool read_level(void *context)
{
	(void)context;
	return atomic_load(&s_input_level);
}

static unsigned env_uint(const char *name, unsigned fallback)
{
	const char *value = getenv(name);

	return (value != NULL && value[0] != '\0') ?
		       (unsigned)strtoul(value, NULL, 10) :
		       fallback;
}

static void handle_key(int key)
{
	if (key == 's') {
		atomic_store(&s_input_level, true);
	} else if (key == 'c') {
		atomic_store(&s_input_level, false);
	} else if (key == 'q') {
		s_stop = 1;
	}
}

int main(void)
{
	static hq_can_t can;
	static er_node_t node;
	const char *iface = getenv("ER_CAN_IFACE");
	er_node_config_t config = { 0 };
	hq_can_config_t can_config;
	er_status_t status;
	er_status_t shown = { 0xff, 0xff, 0xffff, 0xff };
	unsigned run_seconds = env_uint("ER_RUN_SECONDS", 0);
	uint32_t start = osal_task_get_time_ms();
	bool stdin_open = true;

	atomic_init(&s_input_level, false);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	if (iface == NULL || iface[0] == '\0') {
		iface = "vcan0";
	}
	if (hal_posix_can_bind(0, iface) != HAL_OK) {
		fprintf(stderr, "[er-node] cannot bind CAN interface %s\n", iface);
		return 1;
	}
	hq_can_config_default(&can_config, 0);
	if (hq_can_init(&can, &can_config) != HQ_CAN_OK ||
	    hq_can_start(&can) != HQ_CAN_OK) {
		fprintf(stderr, "[er-node] CAN start failed\n");
		return 1;
	}

	config.can = &can;
	{
		unsigned id = env_uint("ER_NODE_ID", 1);

		if (id == 0 || id > ER_NODE_ID_MAX) {
			fprintf(stderr, "[er-node] ER_NODE_ID must be 1..%u\n",
				ER_NODE_ID_MAX);
			(void)hq_can_deinit(&can);
			return 1;
		}
		config.node_id = (uint8_t)id;
	}
	config.read_level = read_level;
	config.active_level = true;
	config.heartbeat_timeout_ms = env_uint("ER_HB_TIMEOUT_MS", 3000);
	config.policy = HQ_LIVENESS_POLICY_FAIL_SAFE;
	if (!er_node_init(&node, &config)) {
		fprintf(stderr, "[er-node] node init failed (id %u)\n",
			(unsigned)config.node_id);
		(void)hq_can_deinit(&can);
		return 1;
	}
	printf("[er-node] node %u on %s, heartbeat timeout %u ms\n",
	       (unsigned)config.node_id, iface, config.heartbeat_timeout_ms);
	fflush(stdout);

	while (!s_stop) {
		struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };

		if (stdin_open && poll(&pfd, 1, 0) > 0 &&
		    (pfd.revents & (POLLIN | POLLHUP)) != 0) {
			char key;

			if (read(STDIN_FILENO, &key, 1) == 1) {
				handle_key(key);
			} else {
				stdin_open = false;
			}
		}
		er_node_step(&node);

		er_node_get_status(&node, &status);
		if (status.state != shown.state ||
		    status.solve_reason != shown.solve_reason ||
		    status.flags != shown.flags) {
			printf("[er-node] state=%s reason=%s attempts=%u%s\n",
			       hq_puzzle_state_name(
				       (hq_puzzle_state_t)status.state),
			       hq_puzzle_solve_reason_name(
				       (hq_puzzle_solve_reason_t)
					       status.solve_reason),
			       (unsigned)status.attempts,
			       (status.flags & ER_STATUS_FLAG_FAILSAFE) ?
				       " FAILSAFE" :
				       "");
			fflush(stdout);
			shown = status;
		}
		if (run_seconds != 0 &&
		    osal_task_get_time_ms() - start >= run_seconds * 1000u) {
			break;
		}
		(void)osal_task_delay_ms(LOOP_PERIOD_MS);
	}

	er_node_deinit(&node);
	(void)hq_can_deinit(&can);
	return 0;
}
