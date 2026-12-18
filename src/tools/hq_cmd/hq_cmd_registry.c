/**
 *******************************************************************************
 * @file    hq_cmd_registry.c
 * @author  Dmytro Shevchenko
 * @brief   Command provider table of the hq_cmd diagnostic tool
 *
 * Every command provider exposes one registration entry point
 * (`hq_cmd_<module>_register()`), implemented in its own file under
 * `commands/`. This file is the table that ties the providers to the
 * configuration:
 *
 *   * the core providers (hello, fs) use the platform core (OSAL) only, so
 *     they are part of every hq_cmd image;
 *   * a module provider enters the table only when its module is enabled
 *     (`CONFIG_HQ_<MODULE>`), and its source file is compiled into hq_cmd under
 *     exactly the same condition (see CMakeLists.txt).
 *
 * The command set of an image therefore follows the defconfig and nothing
 * else: a core-only profile registers the core commands only, the full profile
 * registers the Wi-Fi, MQTT, ThingsBoard and CAN commands as well. Adding the
 * commands of a new module means adding one provider file and one guarded line
 * here - hq_cmd never depends on the module itself, and no module depends on
 * hq_cmd, so the component graph stays acyclic.
 *
 * See docs/HQ_CMD.md for the mechanism and for how to add a module command.
 *******************************************************************************
 */

#include "hq_config.h"
#include "hq_cmd.h"

/* Command providers - one entry point per file under commands/ */
extern void hq_cmd_hello_register(void);
extern void hq_cmd_fs_register(void);
extern void hq_cmd_wifi_register(void);
extern void hq_cmd_mqtt_register(void);
extern void hq_cmd_tb_register(void);
extern void hq_cmd_can_register(void);

void hq_cmd_register_builtin_commands(void)
{
	/* Core commands: available in every hq_cmd image. */
	hq_cmd_hello_register();
	hq_cmd_fs_register();

	/* Module commands: available when the module is enabled. */
#if CONFIG_HQ_WIFI
	hq_cmd_wifi_register();
#endif

#if CONFIG_HQ_MQTT
	hq_cmd_mqtt_register();
#endif

#if CONFIG_HQ_THINGSBOARD
	hq_cmd_tb_register();
#endif

#if CONFIG_HQ_CAN
	hq_cmd_can_register();
#endif
}
