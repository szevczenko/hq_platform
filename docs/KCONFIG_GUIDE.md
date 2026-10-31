# Kconfig Developer Guide

This document explains how the hq_platform Kconfig system works and how to
extend it.

## Overview

hq_platform uses [Kconfig](https://www.kernel.org/doc/html/latest/kbuild/kconfig-language.html)
(via Python [kconfiglib](https://github.com/ulfalber/Kconfiglib)) for
compile-time configuration. The system is architecture-independent and works
across all supported targets (POSIX, ESP32, Zephyr, STM32).

```
Kconfig (root)
├── platform choice: HQ_PLATFORM_{POSIX,ESP,STM32,NXP}
├── source "src/osal/Kconfig"
├── source "src/hal/Kconfig"
├── source "src/hq_storage/Kconfig"
├── source "src/hq_app_services/Kconfig"
├── source "src/hq_input/Kconfig"
├── source "src/wifi/Kconfig"
├── source "src/mongoose/Kconfig"
├── source "src/hq_net/Kconfig"
├── source "src/thingsboard/Kconfig"
├── source "src/cmd/Kconfig"
└── source "src/wifi_provisioning/Kconfig"
```

The root `Kconfig` sources every component in `src/`. Each component owns
exactly one `HQ_<COMPONENT>` enable symbol and models its build-time
dependencies with `depends on` / `select`.

## How it works

```
┌─────────────┐      ┌──────────────────┐      ┌─────────────┐
│  Root       │      │  defconfig/      │      │             │
│  Kconfig    │─────▶│  posix.defconfig │─────▶│ hq_config.h │
│  + sources  │      │  esp.defconfig   │      │             │
└─────────────┘      └──────────────────┘      └─────────────┘
                            │
                     cmake/configure.cmake
                     runs `genconfig`
```

1. Root `Kconfig` sources per-component Kconfig files
2. A defconfig file provides per-target values
3. `configure.cmake` runs `genconfig` to produce `hq_config.h`
4. All source files include `hq_config.h` to access `CONFIG_*` defines

## File locations

| File | Purpose |
|------|---------|
| `Kconfig` | Root — platform selection + `source` statements |
| `src/<component>/Kconfig` | Component enable symbol + component-specific options |
| `defconfig/posix.defconfig` | Default values for POSIX builds |
| `defconfig/esp.defconfig` | Default values for ESP32 builds |
| `defconfig/zephyr.defconfig` | Placeholder for Zephyr builds |
| `cmake/configure.cmake` | Runs genconfig during cmake configure |
| `build_*/hq_config.h` | Generated header (do not edit) |

## Adding a new option to an existing component

1. Edit `src/<component>/Kconfig`
2. Add the config symbol inside the existing `menu ... endmenu` block:

```kconfig
config OSAL_STACK_OVERFLOW_CHECK
  bool "Enable stack overflow checking"
  default y
  help
    Adds runtime stack overflow detection to OSAL tasks.
```

3. Add the default value to each defconfig that needs it:

```
# defconfig/posix.defconfig
CONFIG_OSAL_STACK_OVERFLOW_CHECK=y
```

4. Rebuild: `cmake -B build_posix ...` (genconfig runs automatically)

5. Use in code:
```c
#include "hq_config.h"

#if CONFIG_OSAL_STACK_OVERFLOW_CHECK
    // ...
#endif
```

## Creating Kconfig for a new component

1. Create `src/newcomponent/Kconfig`:

```kconfig
menu "New Component"

config NEWCOMP_BUFFER_SIZE
  int "Buffer size"
  default 1024
  range 64 65536
  help
    Size of the internal buffer in bytes.

endmenu
```

2. Add `source` in root `Kconfig`:

```kconfig
source "src/newcomponent/Kconfig"
```

3. Add defaults to defconfig files:

```
CONFIG_NEWCOMP_BUFFER_SIZE=1024
```

4. Rebuild to verify.

## How defconfig files work

A defconfig file contains one `KEY=value` per line. It sets non-default values
for Kconfig symbols. Symbols not listed use the defaults defined in the
Kconfig files themselves.

- `CONFIG_FOO=y` — boolean enabled
- `# CONFIG_FOO is not set` — boolean disabled (Kconfig comment syntax)
- `CONFIG_BAR=42` — integer value
- `CONFIG_BAZ="hello"` — string value (must be quoted)

### Per-target defaults

Each architecture has its own defconfig. The build system selects the
appropriate one via `HQ_DEFCONFIG`:

```bash
# POSIX
cmake -B build_posix -DHQ_DEFCONFIG=defconfig/posix.defconfig

# ESP (handled by esp.cmake)
cmake -B build_esp -DHQ_DEFCONFIG=defconfig/esp.defconfig
```

## Interactive configuration

### POSIX (menuconfig)

```bash
./scripts/menuconfig.sh
```

This opens a TUI where you can browse and modify all options. Changes are
saved to the active defconfig.

### ESP (idf.py menuconfig)

```bash
cd examples/esp/<example>
source <path-to-esp-idf>/export.sh
idf.py menuconfig
```

Note: ESP-IDF has its own Kconfig system. The hq_platform options appear
under the generated `hq_config.h` via `configure.cmake`, separate from
ESP-IDF's `sdkconfig.h`.

## Example-specific configuration

Examples do NOT add options to the global Kconfig. Instead, they use
`cmake -D` flags passed as compile definitions:

```bash
cmake -B build_posix \
  -DHQ_DEFCONFIG=defconfig/posix.defconfig \
  -DHQ_BUILD_EXAMPLES=ON \
  -DLAMP_MQTT_URL="mqtt://mybroker:1883" \
  -DLAMP_USERNAME="device_token"
```

The example's `CMakeLists.txt` passes these as `-DCONFIG_LAMP_*` defines.
Source files use `#ifndef CONFIG_LAMP_*` for fallback defaults.

## Component symbols

Every component in `src/` exposes exactly one `HQ_<COMPONENT>` enable symbol.
The symbol is defined in the component's own `Kconfig` and is sourced by the
root `Kconfig`. The table below lists the current components, their symbol and
the dependencies expressed in Kconfig (matching the CMake build graph).

| Component | Symbol | Depends on | Default |
|-----------|--------|------------|---------|
| `src/osal` | `HQ_OSAL` | — | `y` |
| `src/hal` | `HQ_HAL` | — | `y` |
| `src/hq_storage` | `HQ_STORAGE` | `HQ_OSAL` | `y` |
| `src/hq_app_services` | `HQ_APP_SERVICES` | `HQ_OSAL` | `y` |
| `src/hq_input` | `HQ_INPUT` | `HQ_HAL` | `y` |
| `src/wifi` | `HQ_WIFI` | `HQ_OSAL` | `y` |
| `src/mongoose` | `HQ_MONGOOSE` | `HQ_OSAL` | `y` |
| `src/mongoose` (MQTT) | `HQ_MQTT` | `HQ_MONGOOSE`, `HQ_NET` | `y` |
| `src/hq_net` | `HQ_NET` | `HQ_OSAL`, `HQ_WIFI` | `y` |
| `src/hq_net` (backend) | `HQ_NET_WIFI` | `HQ_NET` | `y` |
| `src/thingsboard` | `HQ_THINGSBOARD` | `HQ_OSAL`, `HQ_MONGOOSE`, `HQ_MQTT`, `HQ_APP_SERVICES`; derived from `HQ_INTEGRATION_THINGSBOARD` | `y` |
| `src/cmd` | `HQ_CMD` | `HQ_OSAL`, `HQ_WIFI`, `HQ_MONGOOSE`, `HQ_THINGSBOARD` | `y` |
| `src/wifi_provisioning` | `HQ_WIFI_PROVISIONING` | `HQ_OSAL`, `HQ_MONGOOSE`, `HQ_WIFI`, `HQ_NET_WIFI` | `n` |

Defaults preserve the historical build: every component is enabled for the
`posix`, `posix_minimal`, `posix_provisioning`, `esp` and `esp_provisioning`
profiles, except `HQ_WIFI_PROVISIONING`, which is enabled explicitly by the
`posix`, `posix_provisioning` and `esp_provisioning` defconfigs.

Platform selection is a choice:

| Symbol | Meaning | Default |
|--------|---------|---------|
| `HQ_PLATFORM_POSIX` | POSIX (Linux/Windows/macOS) | `y` |
| `HQ_PLATFORM_ESP` | ESP32 (ESP-IDF) | `n` |
| `HQ_PLATFORM_STM32` | STM32 (not implemented, `depends on BROKEN`) | `n` |
| `HQ_PLATFORM_NXP` | NXP (not implemented, `depends on BROKEN`) | `n` |

Integration selection is a choice — exactly one integration per image, and
every option requires the MQTT client:

| Symbol | Meaning | Default |
|--------|---------|---------|
| `HQ_INTEGRATION_NONE` | No integration | `n` |
| `HQ_INTEGRATION_THINGSBOARD` | ThingsBoard (`HQ_THINGSBOARD`) | `y` |
| `HQ_INTEGRATION_HOMEASSISTANT` | Home Assistant MQTT discovery (component follows) | `n` |
| `HQ_INTEGRATION_NODERED` | Node-RED bridge (component follows) | `n` |

`HQ_THINGSBOARD` has no prompt: it follows `HQ_INTEGRATION_THINGSBOARD`, so the
integration and the component it builds can never disagree.

## Configuration validation

A defconfig that cannot be honoured fails at configure time, never at link
time. Two mechanisms are involved:

1. **Kconfig** expresses the forbidden combinations: `HQ_INTEGRATION` is a
   `choice`, and the symbols that need another component declare it with
   `depends on` (`HQ_MQTT` depends on `HQ_NET`, `HQ_WIFI_PROVISIONING` on
   `HQ_NET_WIFI`, every `HQ_INTEGRATION_*` option on `HQ_MQTT`). An interactive
   `menuconfig` therefore cannot select them.
2. **`scripts/validate_config.py`** (run by `cmake/configure.cmake` before the
   configuration is generated) compares what the defconfig asks for with what
   the Kconfig tree resolved. `genconfig` drops unsatisfiable assignments
   silently; the validator turns each one into a `FATAL_ERROR` naming the
   symbol and the dependency it is missing:

   ```text
   CMake Error at cmake/configure.cmake (message):
     Invalid configuration: tests/config_negative/mqtt_without_net.defconfig
     CONFIG_HQ_MQTT=y was requested but the configuration resolves it to 'n'.
       CONFIG_HQ_MQTT=y depends on HQ_MONGOOSE && HQ_NET; unmet: CONFIG_HQ_NET=n.
       Enable the missing dependency or disable CONFIG_HQ_MQTT.
   ```

`scripts/check_profiles.sh` drives both directions: it builds every defconfig
in `defconfig/` (POSIX always, ESP-IDF profiles when `IDF_PATH` is exported)
and requires every defconfig in `tests/config_negative/` to be rejected with
the message declared on its `# expect:` lines.

## Naming conventions

| Pattern | Usage |
|---------|-------|
| `HQ_PLATFORM_*` | Target platform selection |
| `HQ_<COMPONENT>` | Component enable symbol (one per component) |
| `HQ_<COMPONENT>_<OPTION>` | Option that belongs to a component symbol namespace |
| `<COMPONENT>_<OPTION>` | Legacy option prefix retained for existing components (`OSAL_LOG_LEVEL`, `CMD_*`, `MQTT_*`, `MONGOOSE_LOG_LEVEL`, `LITTLEFS_*`) |
| `HQ_PLATFORM_*` in C | `CONFIG_` is added by the generator (`CONFIG_HQ_PLATFORM_ESP`) |
| `HQ_<COMPONENT>` in C | `CONFIG_` is added by the generator (`CONFIG_HQ_WIFI`) |

Rules for the symbol names:

- The Kconfig symbol is written without the `CONFIG_` prefix; generated C
  macros and CMake variables use `CONFIG_<SYMBOL>`.
- Component enable symbols are always `HQ_` followed by the component name in
  upper case, e.g. `HQ_WIFI_PROVISIONING`.
- Sub-options of a component repeat the component enable symbol as their
  prefix, e.g. `HQ_WIFI_PROVISIONING_HTTP_URL` (generated as
  `CONFIG_HQ_WIFI_PROVISIONING_HTTP_URL`).
- New options must use the `HQ_<COMPONENT>_<OPTION>` form; the older
  `<COMPONENT>_<OPTION>` prefixes listed above are kept for existing options.
- Never reuse a component's enable symbol as the name of a sub-option.

## Rules

- Every option must have a `help` text
- Integer options must specify `range min max`
- Use `depends on` for platform-specific options
- Use `source` for mandatory components, `osource` for optional ones
- Keep one `menu ... endmenu` block per component Kconfig file
- Do not put example-specific options in component Kconfig files
- Model a component's dependencies downwards only; a lower layer must never
  depend on a higher one
- Every component enable symbol must appear in exactly one
  `src/<component>/Kconfig` file and be sourced from the root `Kconfig`
