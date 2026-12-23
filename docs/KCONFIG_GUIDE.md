# Kconfig Developer Guide

This document explains how the hq_platform Kconfig system works and how to
extend it.

## Overview

hq_platform uses [Kconfig](https://www.kernel.org/doc/html/latest/kbuild/kconfig-language.html)
(via Python [kconfiglib](https://github.com/ulfalber/Kconfiglib)) for
compile-time configuration. The system is architecture-independent and works
across all supported targets. POSIX and ESP32 profiles are implemented;
other platforms (STM32, NXP) have no symbol until a real port lands.

```
Kconfig (root)
├── platform choice: HQ_PLATFORM_{POSIX,ESP}
├── integration choice: HQ_INTEGRATION_{NONE,THINGSBOARD,HOMEASSISTANT,NODERED}
├── lifecycle gates: HQ_APP_GATE_{NETWORK,PROVISIONING,TLS,SYNC,HEARTBEAT}
├── source "src/core/hq_osal/Kconfig"
├── source "src/hal/hq_hal/Kconfig"
├── source "src/core/hq_storage/Kconfig"
├── source "src/core/hq_app_services/Kconfig"
├── source "src/io/hq_input/Kconfig"
├── source "src/connectivity/hq_wifi/Kconfig"
├── source "src/connectivity/hq_mongoose/Kconfig"
├── source "src/connectivity/hq_mqtt/Kconfig"
├── source "src/connectivity/hq_ota_http/Kconfig"
├── source "src/connectivity/hq_net/Kconfig"
├── source "src/integrations/hq_integration/Kconfig"
├── source "src/integrations/hq_thingsboard/Kconfig"
├── source "src/integrations/hq_homeassistant/Kconfig"
├── source "src/tools/hq_cmd/Kconfig"
└── source "src/connectivity/hq_wifi_provisioning/Kconfig"
```

The root `Kconfig` sources every component in `src/`. Each component owns
exactly one `HQ_<COMPONENT>` enable symbol and models its build-time
dependencies with `depends on` / `select`. The three profile-level menus
(platform, integration, lifecycle gates) live in the root `Kconfig` itself:
they compose the image out of components and therefore belong to the profile
layer, above every component.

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
| `Kconfig` | Root — platform selection, integration choice, lifecycle gates + `source` statements |
| `src/<layer>/<component>/Kconfig` | Component enable symbol + component-specific options |
| `defconfig/posix.defconfig` | Default values for the POSIX profile |
| `defconfig/esp.defconfig` | Default values for the ESP32 profile |
| `defconfig/*.defconfig` | The complete set of profiles (`posix_minimal`, `posix_no_net`, `posix_core_only`, `posix_provisioning`, `esp_core_only`, `esp_provisioning`, `smart_home_wifi`, `smart_home_ha`, `smart_home_ha_esp`) |
| `cmake/configure.cmake` | Runs the validator and genconfig during CMake configure |
| `<build>/hq_config.h` | Generated header (POSIX; do not edit) |
| `<build>/config/hq_config.h` | Generated header (ESP-IDF; do not edit) |

## Adding a new option to an existing component

1. Edit `src/<layer>/<component>/Kconfig`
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

1. Create `src/<layer>/hq_newcomponent/Kconfig`:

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
source "src/<layer>/hq_newcomponent/Kconfig"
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
| `src/core/hq_osal` | `HQ_OSAL` | — | `y` |
| `src/hal/hq_hal` | `HQ_HAL` | — | `y` |
| `src/hal/hq_hal` (CAN API, `hal_can.h`) | `HQ_HAL_CAN` | `HQ_HAL`, `HQ_PLATFORM_POSIX` or `HQ_PLATFORM_ESP` (on-chip TWAI; pins `HQ_HAL_CAN_TWAI_TX_GPIO` / `_RX_GPIO`, default 17 / 18) | `n` |
| `src/fieldbus/hq_can` | `HQ_CAN` | `HQ_OSAL`, `HQ_HAL_CAN` | `n` |
| `src/core/hq_storage` | `HQ_STORAGE` | `HQ_OSAL` | `y` |
| `src/core/hq_app_services` | `HQ_APP_SERVICES` | `HQ_OSAL` | `y` |
| `src/io/hq_input` | `HQ_INPUT` | `HQ_HAL` | `y` |
| `src/connectivity/hq_wifi` | `HQ_WIFI` | `HQ_OSAL` | `y` |
| `src/connectivity/hq_mongoose` | `HQ_MONGOOSE` | `HQ_OSAL` | `y` |
| `src/connectivity/hq_mqtt` | `HQ_MQTT` | `HQ_OSAL`, `HQ_NET`, a backend (`HQ_MQTT_BACKEND_MONGOOSE` today) | `y` |
| `src/connectivity/hq_mqtt` (Mongoose backend) | `HQ_MQTT_BACKEND_MONGOOSE` | `HQ_MONGOOSE` | `y` |
| `src/connectivity/hq_ota_http` | `HQ_OTA_HTTP` | `HQ_OSAL`, `HQ_MONGOOSE` | `y` |
| `src/connectivity/hq_net` | `HQ_NET` | `HQ_OSAL`; at least one backend (`HQ_NET_WIFI \|\| HQ_NET_ETH`) | `y` |
| `src/connectivity/hq_net` (Wi-Fi backend) | `HQ_NET_WIFI` | `HQ_WIFI` | `y` |
| `src/connectivity/hq_net` (Ethernet backend) | `HQ_NET_ETH` | `HQ_PLATFORM_ESP` (stub until `esp_eth` lands) | `n` |
| `src/integrations/hq_integration` | `HQ_INTEGRATION_API` | — (header-only contract, non-prompt) | `y` |
| `src/integrations/hq_thingsboard` | `HQ_THINGSBOARD` | `HQ_OSAL`, `HQ_MQTT`, `HQ_APP_SERVICES`; derived from `HQ_INTEGRATION_THINGSBOARD` | `y` |
| `src/integrations/hq_homeassistant` | `HQ_HOMEASSISTANT` | `HQ_OSAL`, `HQ_MQTT`; derived from `HQ_INTEGRATION_HOMEASSISTANT` | `n` |
| `src/integrations/hq_nodered` | `HQ_NODERED` | `HQ_OSAL`, `HQ_MQTT`; derived from `HQ_INTEGRATION_NODERED` | `n` |
| `src/tools/hq_cmd` | `HQ_CMD` | `HQ_OSAL` (a module command is added only when the module is enabled) | `n` |
| `src/connectivity/hq_wifi_provisioning` | `HQ_WIFI_PROVISIONING` | `HQ_OSAL`, `HQ_MONGOOSE`, `HQ_WIFI`, `HQ_NET`, `HQ_NET_WIFI` | `n` |

Defaults preserve the historical build: every component is enabled for the
`posix`, `posix_minimal`, `posix_provisioning`, `esp` and `esp_provisioning`
profiles, except `HQ_WIFI_PROVISIONING`, which is enabled explicitly by the
`posix`, `posix_provisioning` and `esp_provisioning` defconfigs.

`HQ_CMD` is the exception in the other direction: the CLI is a diagnostic tool
and defaults to `n`, so a production-like image (`defconfig/posix_no_net.defconfig`)
carries no shell. The test/diagnostic profiles enable it explicitly: `posix`,
`posix_minimal`, `posix_provisioning`, `esp`, `esp_provisioning`,
`posix_core_only` and `esp_core_only` (the latter two are the reference
core-only images: CLI on, no module behind it). See `docs/HQ_CMD.md`.

Platform selection is a choice:

| Symbol | Meaning | Default |
|--------|---------|---------|
| `HQ_PLATFORM_POSIX` | POSIX (Linux/Windows/macOS) | `y` |
| `HQ_PLATFORM_ESP` | ESP32 (ESP-IDF) | `n` |

Integration selection is a choice — exactly one integration per image, and
every option requires the MQTT client:

| Symbol | Meaning | Default |
|--------|---------|---------|
| `HQ_INTEGRATION_NONE` | No integration | `n` |
| `HQ_INTEGRATION_THINGSBOARD` | ThingsBoard (`HQ_THINGSBOARD`) | `y` |
| `HQ_INTEGRATION_HOMEASSISTANT` | Home Assistant MQTT discovery (`HQ_HOMEASSISTANT`) | `n` |
| `HQ_INTEGRATION_NODERED` | Node-RED bridge (`HQ_NODERED`, `hq/v1` topic contract) | `n` |

`HQ_THINGSBOARD`, `HQ_HOMEASSISTANT` and `HQ_NODERED` have no prompt: each
follows its `HQ_INTEGRATION_*` option, so the integration and the component it
builds can never disagree, and the choice keeps the three implementations
mutually exclusive.

Network selection is expressed by the network service and its backends. There
is no "none" backend symbol: with no backend the service itself is not
selectable, so "no backend" is exactly "no network":

| Symbol | Meaning | Depends on | Default |
|--------|---------|------------|---------|
| `HQ_NET` | Network service (IP connectivity) | `HQ_OSAL`; a backend (`HQ_NET_WIFI \|\| HQ_NET_ETH`) | `y` |
| `HQ_NET_WIFI` | Wi-Fi network backend | `HQ_WIFI` | `y` |
| `HQ_NET_ETH` | Ethernet network backend (skeleton, no working link until `esp_eth` lands) | `HQ_PLATFORM_ESP` | `n` |

Consequences of the closure:

- A device with no network (no backend, for example `# CONFIG_HQ_NET_WIFI is
  not set` on a device without Ethernet) has no network service, therefore no
  `HQ_MQTT`, no integration, no provisioning and no `HQ_APP_GATE_NETWORK`.
  Nothing has to be switched off by hand; the graph does it.
- `HQ_MQTT` depends on `HQ_NET` (not on `HQ_NET_WIFI`), so once the Ethernet
  backend exists an Ethernet image keeps MQTT and its integration.
- `HQ_MQTT` also depends on the selected transport backend
  (`HQ_MQTT_BACKEND_MONGOOSE` today): the MQTT client is transport-agnostic,
  the backend supplies the network transport.
- `HQ_WIFI_PROVISIONING` depends on `HQ_NET` and `HQ_NET_WIFI`: there is no
  provisioning portal without the Wi-Fi network service.
- The network service has no hard dependency on Wi-Fi: each backend source
  (`src/connectivity/hq_net/backends/wifi`, `src/connectivity/hq_net/backends/eth`) is compiled only when
  its symbol is enabled. The Wi-Fi backend carries the Wi-Fi-specific public
  types (`hq_net_wifi.h`); `hq_net.h` exposes only the backend-independent
  service API.
- `HQ_NET_ETH` is an ESP-IDF platform backend (`depends on HQ_PLATFORM_ESP`).
  The interface and its compilation are in place; the backend is a stub that
  reports the link cannot be brought up until the `esp_eth` implementation
  lands with Ethernet hardware.
- A no-network profile disables `HQ_WIFI`, `HQ_NET`, `HQ_MONGOOSE` and
  `HQ_MQTT` explicitly (see `defconfig/posix_no_net.defconfig`); the component
  list then contains none of the connectivity components.

### MQTT client options

The MQTT client is configured per image; the transport backend is a choice and
the message bound is the only size limit the Home Assistant integration plan
added:

| Symbol | Meaning | Range / default |
|--------|---------|-----------------|
| `HQ_MQTT_BACKEND_MONGOOSE` | MQTT transport backend (choice `HQ_MQTT_BACKEND`) | `y` (the only backend today) |
| `HQ_MQTT_MAX_SUBSCRIPTIONS` | Maximum simultaneous MQTT subscriptions (exact or wildcard filters) | `4..64`, default `10` |
| `MQTT_APP_MESSAGE_MAX_LEN` | Bound of one published/received MQTT message, including the NUL | `512..65536`, default `1536` |
| `MQTT_DEFAULT_ADDRESS` | Broker URL used when `mqtt.json` is absent (empty by default: the client then reports "MQTT address is empty") | string |
| `MQTT_DEFAULT_SSL` | TLS mode used when `mqtt.json` is absent | `n` |

`MQTT_APP_MESSAGE_MAX_LEN` defaults to `HA_DISCOVERY_PAYLOAD_MAX_BYTES`
(`src/integrations/hq_homeassistant/include/ha_discovery.h`) because the Home
Assistant discovery documents are the largest messages the platform publishes:
a dimmable `light` in the default schema carries a state and a brightness
template plus two command topics that each repeat `hq/v1/<site>/<id>`. Measured
with the builder, the leanest such document — a typical device identity
(`lamp01`/`Lamp`) with no optional light key — is 560 bytes including the NUL,
so it no longer fits the historical 512-byte bound, and the largest document the
platform adapter emits, with the contract-maximum integration id, device name
and site id of 64 characters each, is 1396 bytes including the NUL. That leaves
headroom below the 1536-byte default; a product that describes its own entity
set at those maximum identities with every optional key present produces a larger
document, and the builder then reports `HA_DISCOVERY_ERR_BUFFER_TOO_SMALL`
rather than emitting a truncated document.

The bound multiplies through the command queue (`COMMAND_QUEUE_SIZE`) and the
transport state, so a RAM-constrained profile may lower it — but not below the
largest document it publishes. A value outside the range is rejected at
configure time (`tests/config_negative/mqtt_message_bound_too_small.defconfig`),
never silently replaced by the default.

The broker last will is **not** a Kconfig option: it is consumer state of the
MQTT client (`mqtt_app_set_will()` in `mqtt_app.h`), registered by the
integration that owns the availability topic.

### Lifecycle gates

The application state machine (`hq_app_state`, later `core/hq_lifecycle`) only
reports the device `ONLINE` after the gates its profile enables have passed.
The gates are profile-level symbols in the root `Kconfig` (menu
"Application lifecycle") rather than component symbols: a gate depends on
connectivity (`HQ_NET`, `HQ_MQTT`) and on the selected integration, and a core
component must never depend on a higher layer. `HQ_APP_GATE_HEARTBEAT` has no
connectivity dependency, so a fieldbus-only or offline profile still reaches
`ONLINE` through it.

| Symbol | Meaning | Depends on | Default |
|--------|---------|------------|---------|
| `HQ_APP_GATE_NETWORK` | Network link established | `HQ_APP_SERVICES`, `HQ_NET` | `y` |
| `HQ_APP_GATE_PROVISIONING` | Provisioning finished (when provisioning is enabled) | `HQ_APP_SERVICES`, `HQ_APP_GATE_NETWORK`, `HQ_WIFI_PROVISIONING` | `y` |
| `HQ_APP_GATE_TLS` | TLS session to the broker verified | `HQ_APP_SERVICES`, `HQ_MQTT` | `y` |
| `HQ_APP_GATE_SYNC` | Integration published its initial desired state | `HQ_APP_SERVICES`, `HQ_THINGSBOARD` | `y` |
| `HQ_APP_GATE_HEARTBEAT` | First heartbeat of the local liveness logic observed | `HQ_APP_SERVICES` | `y` |

All gates default to `y`, which preserves the historical behaviour (every gate
was always evaluated); a gate whose dependencies are disabled resolves to `n`
on its own — `HQ_APP_GATE_PROVISIONING` is `n` in `esp.defconfig` and
`posix_minimal.defconfig` because they disable `HQ_WIFI_PROVISIONING`. A
defconfig can disable an individual gate explicitly:

```
# CONFIG_HQ_APP_GATE_SYNC is not set
```

Both profile-level menus as they appear in `menuconfig` for the `posix`
profile:

```text
Network
  [*] Network service
  [*] Wi-Fi network backend
  [ ] Ethernet network backend

Application lifecycle
  [*] Network gate (IP connectivity)
  [*] Provisioning gate (Wi-Fi HTTP portal)
  [*] TLS gate (verified broker connection)
  [*] Sync gate (integration desired state)
  [*] Heartbeat gate (liveness)
```

`hq_app_state` honours the gates at compile time: a disabled gate removes its
state and events from the component. A profile with no network gate reaches
`ONLINE` directly from `CONFIGURATION`, or through the `HEARTBEAT` gate when
that gate is enabled; losing a valid heartbeat fails off to `SAFE_OFF`.
`HQ_APP_GATE_PROVISIONING` is a sub-state of the network stage and therefore
also depends on `HQ_APP_GATE_NETWORK`.

## Configuration validation

A defconfig that cannot be honoured fails at configure time, never at link
time. Three mechanisms are involved:

1. **Kconfig** expresses the forbidden combinations: `HQ_INTEGRATION` is a
   `choice`, and the symbols that need another component declare it with
   `depends on` (`HQ_MQTT` depends on `HQ_NET`, `HQ_NET` on a backend
   (`HQ_NET_WIFI` or `HQ_NET_ETH`), `HQ_WIFI_PROVISIONING` on `HQ_NET` and
   `HQ_NET_WIFI`, every `HQ_INTEGRATION_*` option on `HQ_MQTT`, and every
   lifecycle gate on the component whose signal it waits for). An interactive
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
       CONFIG_HQ_MQTT=y depends on HQ_OSAL && HQ_NET && HQ_MQTT_BACKEND_MONGOOSE;
       unmet: CONFIG_HQ_NET=n.
       Enable the missing dependency or disable CONFIG_HQ_MQTT.
   ```
3. **The component `CMakeLists.txt` files** reject a configuration that enables
   a component without a compiled backend (for example `HQ_NET` with neither
   `HQ_NET_WIFI` nor `HQ_NET_ETH`). The network service sources are selected
   per backend, so a disabled backend is never compiled into the service.

`scripts/check_profiles.sh` drives both directions: it builds every defconfig
in `defconfig/` (POSIX always, ESP-IDF profiles when `IDF_PATH` is exported)
and requires every defconfig in `tests/config_negative/` to be rejected with
the message declared on its `# expect:` lines:

| Negative test | Forbidden combination |
|---------------|-----------------------|
| `two_integrations.defconfig` | two options of the `HQ_INTEGRATION` choice |
| `two_integrations_non_thingsboard.defconfig` | two non-ThingsBoard options of the `HQ_INTEGRATION` choice |
| `mqtt_without_net.defconfig` | `HQ_MQTT` without `HQ_NET` |
| `integration_without_mqtt.defconfig` | an integration without `HQ_MQTT` |
| `homeassistant_without_mqtt.defconfig` | `HQ_INTEGRATION_HOMEASSISTANT` without `HQ_MQTT` |
| `provisioning_without_net_wifi.defconfig` | `HQ_WIFI_PROVISIONING` without `HQ_NET_WIFI` |
| `network_without_wifi.defconfig` | `HQ_NET` without any network backend |
| `eth_backend_without_wifi.defconfig` | the ESP-only Ethernet backend requested on a POSIX profile |
| `gate_tls_without_mqtt.defconfig` | `HQ_APP_GATE_TLS` without `HQ_MQTT` |
| `gate_sync_without_integration.defconfig` | `HQ_APP_GATE_SYNC` without the integration |
| `mqtt_message_bound_too_small.defconfig` | `MQTT_APP_MESSAGE_MAX_LEN` below its documented range (`512..65536`) |

## Naming conventions

| Pattern | Usage |
|---------|-------|
| `HQ_PLATFORM_*` | Target platform selection |
| `HQ_INTEGRATION_*` | Broker-facing integration selection (one per image) |
| `HQ_APP_GATE_*` | Lifecycle gate of the application state machine |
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
- Keep profile-level selection (platform, integration, lifecycle gates) in the
  root `Kconfig`: those symbols compose components, so they must not live in a
  component Kconfig file (that would make a lower layer reference a higher one)
- Do not put example-specific options in component Kconfig files
- Model a component's dependencies downwards only; a lower layer must never
  depend on a higher one
- Every component enable symbol must appear in exactly one
  `src/<layer>/<component>/Kconfig` file and be sourced from the root `Kconfig`
