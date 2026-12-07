/*
 * core_cli - the smallest complete hq_platform example.
 *
 * Demonstrates the platform core only:
 *
 *   - OSAL     : the task/time abstraction of the platform;
 *   - storage  : the LittleFS-backed storage service, mounted through OSAL;
 *   - hq_cmd   : the diagnostic CLI with its core commands (hello, fs).
 *
 * The same source is used by the POSIX host build (examples/core_cli) and by
 * the ESP-IDF project (examples/core_cli/esp). It is built with the
 * core_only profile (defconfig/posix_core_only.defconfig or
 * defconfig/esp_core_only.defconfig): no Wi-Fi, no Mongoose, no network and no
 * MQTT. The command set therefore depends only on CONFIG_HQ_CMD and the core
 * commands the defconfig enables.
 *
 * The example registers three commands of its own (status, echo, exit) on top
 * of the built-in core commands to show how an application extends the CLI
 * without touching hq_cmd itself.
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#if CONFIG_HQ_PLATFORM_POSIX
#include <termios.h>
#include <unistd.h>
#endif

#include "hq_config.h"
#include "hq_cmd.h"
#include "hq_storage.h"
#include "osal_mount.h"
#include "osal_task.h"

#if CONFIG_HQ_PLATFORM_POSIX
/* POSIX: the OSAL LittleFS backend works on a regular file. */
#define CORE_CLI_STORAGE_DEVICE "/tmp/hq_core_cli_littlefs.img"
#define CORE_CLI_STORAGE_MOUNT "/"
#else
/* ESP: the OSAL LittleFS backend works on a data partition. */
#define CORE_CLI_STORAGE_DEVICE "storage"
#define CORE_CLI_STORAGE_MOUNT "/littlefs"
#endif

static const char *const core_cli_directories[] = { "config", "logs" };

static void core_cli_storage_failure(hq_storage_status_t status,
				     void *user_data)
{
	(void)user_data;
	printf("core_cli: storage failure (%d)\n", (int)status);
}

/*
 * Mount the storage service. A fresh system (POSIX: no image file yet, ESP: an
 * unformatted partition) has no filesystem, so the mount fails with
 * HQ_STORAGE_ERR_MOUNT once. That is the only case in which the example
 * formats the backing store and retries; a corrupt store on a real product
 * must not be erased implicitly. When no storage is available the CLI still
 * starts, so the core commands remain usable.
 */
static bool core_cli_storage_start(void)
{
	hq_storage_config_t config = {
		.partition_label = CORE_CLI_STORAGE_DEVICE,
		.mount_point = CORE_CLI_STORAGE_MOUNT,
		.directories = core_cli_directories,
		.directory_count = sizeof(core_cli_directories) /
				   sizeof(core_cli_directories[0]),
		.on_failure = core_cli_storage_failure,
		.user_data = NULL,
	};

	hq_storage_status_t status = hq_storage_init(&config);
	if (status == HQ_STORAGE_ERR_MOUNT) {
		(void)osal_initfs(NULL, CORE_CLI_STORAGE_DEVICE,
				  CORE_CLI_STORAGE_MOUNT, 0U, 0U);
		(void)osal_mkfs(NULL, CORE_CLI_STORAGE_DEVICE,
				CORE_CLI_STORAGE_MOUNT, 0U, 0U);
		status = hq_storage_init(&config);
	}

	if (status != HQ_STORAGE_OK) {
		printf("core_cli: storage not available (%d); CLI continues\n",
		       (int)status);
		return false;
	}

	printf("core_cli: storage mounted at %s\n", CORE_CLI_STORAGE_MOUNT);
	return true;
}

static void core_cli_status_handler(hq_cmd_cli_t *cli, char *args,
				    void *context)
{
	(void)cli;
	(void)args;
	(void)context;

	printf("core_cli: osal + storage + hq_cmd, network disabled\n");
	printf("uptime: %u ms\n", (unsigned)osal_task_get_time_ms());
	printf("storage: %s\n", hq_storage_is_mounted() ? "mounted" :
							   "not mounted");
}

static void core_cli_echo_handler(hq_cmd_cli_t *cli, char *args, void *context)
{
	(void)cli;
	(void)context;

	printf("echo: %s\n", (args != NULL && args[0] != '\0') ? args :
								"<empty>");
}

static void core_cli_exit_handler(hq_cmd_cli_t *cli, char *args, void *context)
{
	(void)cli;
	(void)args;
	(void)context;

	printf("core_cli: shutting down\n");
	hq_cmd_stop();
}

static bool core_cli_register_commands(void)
{
	const hq_cmd_binding_t bindings[] = {
		{
			.name = "status",
			.help = "Show core_cli status",
			.tokenize_args = false,
			.context = NULL,
			.handler = core_cli_status_handler,
		},
		{
			.name = "echo",
			.help = "Echo the provided text",
			.tokenize_args = false,
			.context = NULL,
			.handler = core_cli_echo_handler,
		},
		{
			.name = "exit",
			.help = "Stop the CLI and exit",
			.tokenize_args = false,
			.context = NULL,
			.handler = core_cli_exit_handler,
		},
	};

	for (size_t i = 0; i < sizeof(bindings) / sizeof(bindings[0]); ++i) {
		if (hq_cmd_register(&bindings[i]) != 0) {
			return false;
		}
	}
	return true;
}

static int core_cli_run(void)
{
	int result = 0;

#if CONFIG_HQ_PLATFORM_POSIX
	struct termios original_stdin;
	bool restore_stdin = false;

	/* A pipe or a file has no terminal attributes; keep the default line
	 * discipline so the example can also be driven non-interactively
	 * (the smoke test does exactly that). */
	if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &original_stdin) == 0) {
		struct termios raw_stdin = original_stdin;
		cfmakeraw(&raw_stdin);
		if (tcsetattr(STDIN_FILENO, TCSANOW, &raw_stdin) == 0) {
			restore_stdin = true;
		}
	}
#endif

	printf("\n=============================================\n");
	printf("              hq_platform core_cli           \n");
	printf("=============================================\n");
	printf("core only: osal, storage, hq_cmd; no network\n\n");

	(void)core_cli_storage_start();

	if (hq_cmd_init() != 0) {
		printf("core_cli: failed to initialize the CLI\n");
		result = 1;
		goto out;
	}

	if (!core_cli_register_commands()) {
		printf("core_cli: failed to register commands\n");
		hq_cmd_deinit();
		result = 1;
		goto out;
	}

	printf("Type 'help' to list commands, 'exit' to quit.\n");
	hq_cmd_process();
	hq_cmd_wait();
	hq_cmd_deinit();
	(void)hq_storage_deinit();
	printf("core_cli stopped.\n");

out:
#if CONFIG_HQ_PLATFORM_POSIX
	if (restore_stdin) {
		(void)tcsetattr(STDIN_FILENO, TCSANOW, &original_stdin);
	}
#endif
	return result;
}

#ifdef CONFIG_HQ_PLATFORM_ESP
void app_main(void)
{
	(void)core_cli_run();
}
#else
int main(void)
{
	return core_cli_run();
}
#endif
