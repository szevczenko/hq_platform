# ESP CMD Output Configuration

CMD output on ESP32 supports two backends, configured in `Kconfig` under **Command Line**.

## Console mode (default)

Set `CONFIG_CMD_ESP_OUTPUT_CONSOLE=y` in defconfig.

CMD output uses `putchar()` which goes through the ESP-IDF console UART.
You must configure the console UART in your project's `menuconfig`:

```
Component Config → ESP System Settings → Console Output
  CONFIG_ESP_CONSOLE_UART_DEFAULT=y
  CONFIG_ESP_CONSOLE_UART_NUM=0          # match your hardware
  CONFIG_ESP_CONSOLE_UART_BAUDRATE=115200
```

## Direct UART mode

Set `CONFIG_CMD_ESP_OUTPUT_UART=y` in defconfig, then configure:

```
CONFIG_CMD_ESP_UART_NUM=1        # 0, 1, or 2 — avoid the console port
CONFIG_CMD_ESP_UART_BAUDRATE=115200
```

CMD initializes the selected UART in `hq_cmd_init()` and writes directly
via `uart_write_bytes()`. UART mode also supports input:
`hq_cmd_platform_read_char()` reads from the configured UART via `uart_read_bytes()`.

## Files

| File | Role |
|------|------|
| `src/tools/hq_cmd/Kconfig` | Configuration symbols under "Command line" (`HQ_CMD` and the `CMD_*` options) |
| `src/tools/hq_cmd/platforms/esp/hq_cmd_platform.c` | ESP output HAL |
| `src/tools/hq_cmd/platforms/posix/hq_cmd_platform.c` | POSIX output HAL |

## Adding new commands

A command is a provider file `src/tools/hq_cmd/commands/hq_cmd_<name>.c` that exposes
one `hq_cmd_<name>_register()` entry point, uses `hq_cmd_print()` for output and
adds its bindings with the public `hq_cmd_register()` API (`hq_cmd_binding_t`):

* a command that needs the platform core (OSAL) only is a *core* command: add
  the file to `CMD_COMMAND_SOURCES` and call its entry point from
  `hq_cmd_register_builtin_commands()` in `src/tools/hq_cmd/hq_cmd_registry.c`;
* a command that drives a module (`hq_wifi`, `hq_mqtt`, `hq_thingsboard`, ...) is a *module*
  command: add both the source file and the module dependency to the matching
  `if(CONFIG_HQ_<MODULE>)` block of `src/tools/hq_cmd/CMakeLists.txt`, and guard the
  call in `hq_cmd_registry.c` with the same symbol.

The result is configuration driven: a module command exists in an image
exactly when the module is enabled in the defconfig. See
[HQ_CMD.md](HQ_CMD.md).
