# HQ Platform

## Prerequisites

- CMake >= 3.16
- C99-compatible compiler (GCC, Clang)
- pthreads (POSIX builds)
- ESP-IDF (ESP32 builds)

Initialize submodules before the first build:

```bash
git submodule update --init --recursive
```

## Build (POSIX)

```bash
cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig
cmake --build build
```

## Build with tests

```bash
cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig -DHQ_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build -L unit --output-on-failure
```

A single test executable can also be run directly, for example
`./build/tests/osal_tests`.

## Build with examples

```bash
cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig -DHQ_BUILD_EXAMPLES=ON
cmake --build build
```

## Build (ESP32)

Requires ESP-IDF environment to be sourced (`. $IDF_PATH/export.sh`).

The repository itself is a collection of ESP-IDF components under `src/`.
ESP-IDF projects consume them as an external component collection (see
[Integrating into a downstream ESP-IDF application](#integrating-into-a-downstream-esp-idf-application)),
or you can build one of the in-tree examples, e.g.:

```bash
cd examples/esp/osal_demo
idf.py set-target esp32
idf.py build
```

The ESP platform is selected automatically when `ESP_PLATFORM` is defined by the IDF toolchain.

## Integrating into a downstream ESP-IDF application

Downstream ESP-IDF applications consume `hq_platform` as an external
collection of ESP-IDF components. The components live under
`src/<layer>/<component>/`: one self-contained ESP-IDF component per
directory (for example `src/core/hq_osal`, `src/connectivity/hq_wifi`,
`src/tools/hq_cmd`), each registered with `idf_component_register()` from its
own `CMakeLists.txt`. Every component name carries the `hq_` prefix, so it
never collides with a component shipped by ESP-IDF (see
[docs/HQ_PLATFORM_BUILD_SYSTEM.md](docs/HQ_PLATFORM_BUILD_SYSTEM.md) section
16). Downstream projects point ESP-IDF at those component directories via
`EXTRA_COMPONENT_DIRS`; they never copy `hq_platform` source files into their
own tree. The layer tree, the allowed dependency directions and the profile
definitions are described in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

### Repository component layout

The repository is grouped into the layers of the target architecture:
`core`, `hal`, `io`, `domain`, `connectivity`, `integrations` and `tools`.
The `fieldbus` layer is reserved for the deferred CAN task plan (CAN,
CANopen, J1939/ISOBUS, CAN FOTA); no component lives there yet.

| Path | Component (IDF name) | Layer | Notes |
|------|----------------------|-------|-------|
| `src/core/hq_osal` | `hq_osal` | core | OS Abstraction Layer (tasks, semaphores, queues, timers, filesystem) |
| `src/core/hq_storage` | `hq_storage` | core | Storage services on top of the OSAL filesystem API |
| `src/core/hq_app_services` | `hq_app_services` | core | JSON documents, device info, application lifecycle state machine |
| `src/hal/hq_hal` | `hq_hal` | hal | Hardware abstraction layer; public API in `src/hal/hq_hal/include`. The directory basename is the ESP-IDF component name, so it never shadows the framework `hal` component |
| `src/io/hq_input` | `hq_input` | io | Buttons / input events on top of the HAL |
| `src/domain/hq_liveness` | `hq_liveness` | domain | Pure heartbeat/watchdog and fail-safe logic (injected clock, no I/O) |
| `src/domain/hq_puzzle` | `hq_puzzle` | domain | Escape-room puzzle API: C vtable, state machine, static puzzle list |
| `src/connectivity/hq_wifi` | `hq_wifi` | connectivity | Wi-Fi management |
| `src/connectivity/hq_mongoose` | `hq_mongoose` | connectivity | Mongoose networking layer: HTTP/DNS engine, poll-thread process, captive DNS responder |
| `src/connectivity/hq_net` | `hq_net` | connectivity | Backend-independent network service; the Wi-Fi or Ethernet backend is selected in Kconfig |
| `src/connectivity/hq_mqtt` | `hq_mqtt` | connectivity | MQTT client and broker configuration with a transport-independent public API; the transport backend is selected in Kconfig (`HQ_MQTT_BACKEND_MONGOOSE` today). Owns the broker last will (`mqtt_app_set_will()`) and the verified-TLS apply (`mqtt_config_apply_verified()`) the integrations compose |
| `src/connectivity/hq_ota_http` | `hq_ota_http` | connectivity | HTTP OTA transport: downloads a firmware image over Mongoose and streams it into the OSAL OTA slot (optional; requires `hq_osal` and `hq_mongoose`) |
| `src/connectivity/hq_wifi_provisioning` | `hq_wifi_provisioning` | connectivity | Wi-Fi HTTP provisioning (optional) |
| `src/integrations/hq_integration` | `hq_integration` | integrations | Header-only integration contract (`hq_integration.h`); the selected integration implements it |
| `src/integrations/hq_thingsboard` | `hq_thingsboard` | integrations | ThingsBoard client (the `HQ_INTEGRATION_THINGSBOARD` choice) |
| `src/integrations/hq_homeassistant` | `hq_homeassistant` | integrations | Home Assistant MQTT discovery: discovery documents, state/availability topics and the command subscription (the `HQ_INTEGRATION_HOMEASSISTANT` choice; see [src/integrations/hq_homeassistant/README.md](src/integrations/hq_homeassistant/README.md)) |
| `src/tools/hq_cmd` | `hq_cmd` | tools | Command-line interface (diagnostic/developer tool, optional: `CONFIG_HQ_CMD`, disabled by default). The commands of a module are compiled in only when that module is enabled in the configuration (see [docs/HQ_CMD.md](docs/HQ_CMD.md)) |
| `cmake/hq_components.cmake` | — | — | Single registry of components (name -> directory -> Kconfig symbol) and the source of `EXTRA_COMPONENT_DIRS` |
| `cmake/configure.cmake` | — | — | Generates `hq_config.h` / `hq_config.cmake` from Kconfig + defconfig |
| `cmake/codegen.cmake` | — | — | Build-time contract code generation (`contracts/` -> headers in the build directory) |
| `cmake/esp.cmake`, `cmake/modules.cmake` | — | — | ESP platform flags and vendored-library paths |
| `tools/layers.yml`, `tools/check_deps.py` | — | — | Layer matrix and the dependency checker (`--strict` in CI) |
| `tools/codegen/` | — | — | Contract validator and C header generator (see [docs/CONTRACTS.md](docs/CONTRACTS.md)) |
| `contracts/devices/*.yaml`, `contracts/mqtt.asyncapi.yaml` | — | — | Source of truth for the device model (entities, commands, parameters) and the MQTT topic contract (see [docs/CONTRACTS.md](docs/CONTRACTS.md)) |
| `defconfig/*.defconfig` | — | — | hq_platform configuration presets (profiles) |
| `third_party/` | — | — | vendored submodules (littlefs, mongoose, embedded-cli, cJSON, mbedtls) |

`main/` and `examples/` are repository-internal demo projects and are not required by downstream consumers.

### Expected directory layout: cloning into a downstream project

`hq_platform` works from any location inside the application tree, but it must
**not** be placed under the application's `components/` directory. The
repository root is an application-level CMake project: its root `CMakeLists.txt`
calls `include($ENV{IDF_PATH}/tools/cmake/project.cmake)` and `project()` when
`ESP_PLATFORM` is defined. It is not an ESP-IDF component and does not call
`idf_component_register()`. ESP-IDF auto-discovers every directory under
`components/` as a component, so a clone/submodule of the repository root there
would be executed as a component and trigger a nested-project configuration
failure before the `src/*` components are discovered.

The conventional location is therefore outside `components/`, for example
`<app>/external/hq_platform`:

```
my_app/
├─ CMakeLists.txt
├─ external/
│  └─ hq_platform/        # git clone of hq_platform
│     ├─ CMakeLists.txt
│     ├─ cmake/
│     ├─ defconfig/
│     ├─ src/
│     │  ├─ core/hq_osal/
│     │  ├─ hal/hq_hal/
│     │  ├─ io/hq_input/
│     │  ├─ domain/hq_liveness/
│     │  ├─ domain/hq_puzzle/
│     │  ├─ connectivity/hq_wifi/
│     │  ├─ connectivity/hq_mongoose/
│     │  ├─ connectivity/hq_net/
│     │  ├─ connectivity/hq_mqtt/
│     │  ├─ connectivity/hq_ota_http/
│     │  ├─ connectivity/hq_wifi_provisioning/
│     │  ├─ integrations/hq_integration/
│     │  ├─ integrations/hq_thingsboard/
│     │  ├─ integrations/hq_homeassistant/
│     │  └─ tools/hq_cmd/
│     └─ third_party/        # nested submodules
└─ main/
   ├─ CMakeLists.txt
   └─ app_main.c
```

Whatever location is chosen, the same path must be used for `HQ_REPO_ROOT` and
for the component registry (see `cmake/hq_components.cmake` below), and only the
`src/*` component directories are registered — never the repository root.

### Expected directory layout: Git submodule

Add the submodule outside `components/` for the same reason as a clone — the
repository root is an application-level CMake project (it includes
`project.cmake`), not an ESP-IDF component, so it must not be auto-discovered
by ESP-IDF:

```
git submodule add <hq_platform-url> external/hq_platform
git submodule update --init --recursive
```

`--recursive` is required: `hq_platform` vendors `third_party/littlefs`,
`third_party/mongoose`, `third_party/embedded-cli`, `third_party/cJSON` and
`third_party/mbedtls` as its own submodules (plus `tests/unity` for test
builds), so they must be initialized before the components can build.

```
my_app/
├─ .gitmodules
├─ CMakeLists.txt
├─ external/
│  └─ hq_platform/          # submodule
│     └─ third_party/       # initialized via --recursive
└─ main/
   ├─ CMakeLists.txt
   └─ app_main.c
```

### Component discovery via `EXTRA_COMPONENT_DIRS`

The component directories are not maintained by hand: `cmake/hq_components.cmake`
is the single registry of hq_platform components (name -> directory -> Kconfig
symbol). Use it to fill `EXTRA_COMPONENT_DIRS`, naming the components the
application needs — including the ones pulled in transitively (for example
`hq_osal` via `hq_mongoose` or `hq_wifi`), because ESP-IDF only scans the directories
it is given:

```cmake
include(${HQ_REPO_ROOT}/cmake/hq_components.cmake)
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS
  hq_osal
  hq_mongoose
  hq_mqtt                # only if needed
  hq_wifi                # only if needed
  hq_wifi_provisioning   # only if needed
  hq_thingsboard         # only if needed
  hq_cmd                 # only if needed
  hq_hal                 # only if needed
)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})
```

Resolution rules:

- Component names are resolved through the registry, so directory paths (and
  the `src/hal/hq_hal` ESP entry point of the HAL) are never copied.
- Only components enabled in the Kconfig configuration are returned; a
  component disabled by the defconfig is never offered to ESP-IDF and none of
  its sources is compiled.
- Naming a component that the configuration disables is a fatal configure
  error, not a link error.

The includes must run before `$ENV{IDF_PATH}/tools/cmake/project.cmake`, and
after `cmake/configure.cmake` + the generated `hq_config.cmake` (the registry
reads the `CONFIG_*` values). The in-tree examples (`examples/esp/*`) use
exactly this mechanism; `examples/esp/osal_demo` requests only `hq_osal`.
See `docs/HQ_PLATFORM_BUILD_SYSTEM.md` §15 for the full specification and for
the documented reason why a disabled component is skipped instead of being
registered as an empty component.

### ESP-IDF component-manager integration

`hq_platform` ships no `idf_component.yml` / `dependencies.yml` manifests and
is not published to the ESP-IDF component registry, so `hq_platform` cannot
be pulled in through the component manager. Do not add it to
`dependencies.yml` or `idf_component.yml`. The supported discovery mechanism
is `EXTRA_COMPONENT_DIRS` described above.

### Public header inclusion rule

Applications include only public headers. Public header directories per
component:

| Component | Public include directory | Public headers |
|-----------|--------------------------|---------------|
| `hq_osal` | `src/core/hq_osal/include` | `osal_assert.h`, `osal_bin_sem.h`, `osal_common_type.h`, `osal_count_sem.h`, `osal_dir.h`, `osal_error.h`, `osal_file.h`, `osal_log.h`, `osal_macro.h`, `osal_mount.h`, `osal_mutex.h`, `osal_ota.h`, `osal_ota_state.h`, `osal_queue.h`, `osal_task.h`, `osal_time.h`, `osal_timer.h` |
| `hq_cmd`  | `src/tools/hq_cmd/include` | `hq_cmd.h` |
| `hq_mongoose` | `src/connectivity/hq_mongoose` | `mongoose.h`, `mongoose_process.h`, `captive_dns_server.h` |
| `hq_mqtt` | `src/connectivity/hq_mqtt/include` | `mqtt_app.h`, `mqtt_config.h` |
| `hq_ota_http` | `src/connectivity/hq_ota_http/include` | `hq_ota_http.h` |
| `hq_wifi` | `src/connectivity/hq_wifi` | `wifi_config.h`, `wifi_managment.h`, `wifi_utils.h`, `wifi_hal_driver.h` |
| `hq_wifi_provisioning` | `src/connectivity/hq_wifi_provisioning` | `wifi_http_provisioning.h`, `wifi_provisioning_controller.h` |
| `hq_integration` | `src/integrations/hq_integration/include` | `hq_integration.h` (integration contract: init, publish_state, on_command, status; the verified-TLS configuration fields and the state document) |
| `hq_thingsboard` | `src/integrations/hq_thingsboard/include` | all `tb_*.h` (e.g. `tb_client.h`, `tb_telemetry.h`, `tb_attributes.h`, `tb_rpc.h`, `tb_provision.h`, `tb_claim.h`, `tb_firmware_update.h`) |
| `hq_homeassistant` | `src/integrations/hq_homeassistant/include` | `ha_discovery.h` (discovery builder for products that describe their own entity set; application code that publishes the state document does not need it) |

Uses:

```c
#include "osal_task.h"       /* OK: hq_osal public header */
#include "mongoose.h"        /* OK: hq_mongoose public header */
#include "hq_integration.h"  /* OK: integration contract (application code) */
```

The `tb_*.h` headers belong to the ThingsBoard integration component and to
its own examples in `examples/common` and `examples/esp` (the `thingboard_*`
sources and projects).
Application code depends on the integration contract (`hq_integration.h`), not
on a specific integration: the profile selects ThingsBoard, Home Assistant or
Node-RED and the corresponding component implements the contract. A profile
with `HQ_INTEGRATION_NONE` builds without any integration component and its
`tb_*` headers.

Inclusion rules:

- Include only public headers from the table above.
- Never include implementation files or private/platform-specific headers:
  - `src/core/hq_osal/include/osal_log_impl.h` — an implementation helper that lives
    in the public include directory but is not part of the public OSAL API,
  - `src/core/hq_osal/posix/**` and `src/core/hq_osal/esp/**` (`osal_impl_*.h`, `*_impl.c`, ...),
  - `src/core/hq_osal/common/osal_sha256.h` — the internal SHA-256 core the OSAL OTA
    slot uses to verify an image checksum; it is not part of the public OSAL
    API and no other component may depend on it,
  - `src/tools/hq_cmd/include/hq_cmd_internal.h`,
  - `src/integrations/hq_thingsboard/tb_provision_internal.h`,
  - `src/connectivity/hq_wifi/wifidrv.h` — not part of the public Wi-Fi API: it
    unconditionally includes `app_config.h`, which is provided by the
    application, not by `hq_platform`,
  - any `src/**/platforms/**` implementation headers,
  - any `*.c` file under `src/`.
- `hq_config.h` is a generated public header (see below); include it as
  `"hq_config.h"` but never edit it and never include generated files from
  another application's build directory.
- Rely on IDF `REQUIRES` as usual: requiring an hq_platform component makes its
  public include directory visible to your component.

### OSAL filesystem mount/format semantics (no format on mount failure)

The OSAL LittleFS backends (`src/core/hq_osal/esp/osal_mount_impl.c`,
`src/core/hq_osal/posix/osal_mount_impl.c`) follow a strict mount/format contract
:

- **`osal_mount()` never formats.** If the filesystem is missing or corrupt,
  the mount fails with `OSAL_ERROR` and the partition/volume contents are left
  completely untouched (`format_if_mount_failed = false` in the ESP backend).
  An ordinary boot-time mount error must therefore never silently destroy
  credentials or manufacturing state.
- **Formatting happens only through explicit entry points**: `osal_mkfs()`,
  `osal_rmfs()` (and `osal_initfs()` volume setup, plus provisioning flows).
  On ESP the ESP-IDF 5.x register-format-unregister trick
  (`esp_vfs_littlefs_register()` with `format_if_mount_failed = true`,
  then `esp_vfs_littlefs_unregister()`) is used inside those explicit paths
  only.
- Recovery from a corrupt filesystem is a product decision (e.g. a
  manufacturing/provisioning flow), never an automatic reaction to a mount
  error.

See `src/core/hq_osal/include/osal_mount.h` and
`tests/osal/osal_mount_test.c`
(`test_mount_failure_preserves_contents`,
`test_explicit_format_paths_still_work`) for the normative behavior and the
regression tests. On-target verification of the ESP path:

1. `idf.py -p <port> erase-flash`, then boot: the first `osal_mount()` after a
   successful `osal_mkfs()` must succeed (explicit format path works).
2. Corrupt the `storage` partition (e.g. `esptool.py erase_region` over it):
   the next boot must report the mount failure and leave the partition
   unformatted — a repeat mount keeps failing instead of auto-formatting.

### Required Kconfig options

`hq_platform` has its own Kconfig system, separate from ESP-IDF's sdkconfig.
Set the `HQ_DEFCONFIG` CMake variable in your top-level `CMakeLists.txt` to a
`hq_platform` defconfig preset (or your own defconfig) before including
`${HQ_REPO_ROOT}/cmake/configure.cmake`.

- Every build must enable exactly one platform symbol:
  - `CONFIG_HQ_PLATFORM_ESP=y` for ESP-IDF builds (`CONFIG_HQ_PLATFORM_POSIX` stays `n`),
  - `CONFIG_HQ_PLATFORM_POSIX=y` for POSIX builds.
- The preset `defconfig/esp.defconfig` already contains the correct values;
  point `HQ_DEFCONFIG` at it, or supply your own defconfig file that enables
  exactly one platform symbol.
- Component options are consumed by sources through the generated
  `hq_config.h`:
  - `hq_osal`: `CONFIG_OSAL_LOG_LEVEL`.
  - `hq_cmd`: `CONFIG_HQ_CMD` (enable) and `CONFIG_CMD_ESP_OUTPUT_CONSOLE` / `CONFIG_CMD_ESP_OUTPUT_UART` (choice), `CONFIG_CMD_ESP_UART_NUM`, `CONFIG_CMD_ESP_UART_BAUDRATE`, `CONFIG_CMD_INPUT_TASK_STACK_SIZE`, `CONFIG_CMD_RX_BUFFER_SIZE`, `CONFIG_CMD_BUFFER_SIZE`, ...
  - `hq_mongoose`: `CONFIG_MONGOOSE_LOG_LEVEL`, ...
  - `hq_mqtt`: `CONFIG_HQ_MQTT_BACKEND_MONGOOSE` (choice `HQ_MQTT_BACKEND`) and `CONFIG_MQTT_DEFAULT_ADDRESS`, `CONFIG_MQTT_DEFAULT_SSL`, `CONFIG_MQTT_DEFAULT_TOPIC_PREFIX`, `CONFIG_MQTT_DEFAULT_POST_TOPIC`, `CONFIG_MQTT_DEFAULT_USERNAME`, `CONFIG_MQTT_DEFAULT_PASSWORD`, `CONFIG_MQTT_DEFAULT_CLIENT_ID`, `CONFIG_MQTT_APP_MESSAGE_MAX_LEN`, ...
  - `hq_wifi_provisioning`: `CONFIG_HQ_WIFI_PROVISIONING` and its sub-options (`CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK`, `CONFIG_HQ_WIFI_PROVISIONING_FALLBACK_ATTEMPTS`, `CONFIG_HQ_WIFI_PROVISIONING_HTTP_URL`, `CONFIG_HQ_WIFI_PROVISIONING_DNS_URL`, `CONFIG_HQ_WIFI_PROVISIONING_DNS_TTL`, `CONFIG_HQ_WIFI_PROVISIONING_SUCCESS_GRACE_MS`, `CONFIG_HQ_WIFI_PROVISIONING_BODY_MAX`); the preset `defconfig/esp_provisioning.defconfig` enables them.
- These options are generated into `build/config/hq_config.h` by
  `cmake/configure.cmake` (which also emits `build/config/hq_config.cmake`).
  They are not ESP-IDF sdkconfig options.

### Minimum ESP-IDF version and supported targets

- The repository-defined minimum ESP-IDF version is **>= 5.0**: the OSAL
  LittleFS backend rejects older versions in
  `src/core/hq_osal/esp/littlefs_impl/esp_littlefs.c`
  (`#error "esp_littlefs requires esp-idf >=5.0"`).
- The repository's automated CI (GitHub Actions,
  `.github/workflows/build.yml`) builds the ESP examples and
  `tests/platform/esp` with ESP-IDF **v5.5.4**
  (`espressif/esp-idf-ci-action`, `esp_idf_version: v5.5.4`); that is the
  version verified by the repository.
- The local `scripts/esp_build.sh` Docker helper is a convenience script that
  builds with the `espressif/idf:v6.0` image; it is not the CI-verified
  version and does not change the >= 5.0 source-enforced minimum.
- The supported/verified target is **`esp32`**: the committed example
  `sdkconfig` files (`examples/esp/cmd_demo`, `examples/esp/thingboard_fwu`,
  `examples/esp/wifi_provisioning_demo`) select `CONFIG_IDF_TARGET=esp32`,
  and `scripts/esp_build.sh` hardcodes `IDF_TARGET=esp32`. No other ESP32
  variant is verified by the repository.
- CMake >= 3.16 and a C99 compiler are required (POSIX and ESP builds).
- `hq_platform` requires pre-built physical boards for hardware-in-the-loop
  testing; CI runs POSIX unit tests and the ESP examples are built with
  the IDF toolchain described above.

### Minimal downstream application

A minimal app that uses `hq_osal` and `hq_mongoose`:

`my_app/CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.16)

# hq_platform is cloned/submoduled into <app>/external/hq_platform.
get_filename_component(HQ_REPO_ROOT
  "${CMAKE_CURRENT_LIST_DIR}/external/hq_platform" ABSOLUTE)

# hq_platform compile-time configuration (Kconfig preset).
set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/esp.defconfig")

# hq_platform CMake helpers: Kconfig -> hq_config.h, ESP flags, lib paths.
include(${HQ_REPO_ROOT}/cmake/configure.cmake)
# Load the generated CMake configuration (CONFIG_* variables). Required for
# every consumer of the generated hq_platform configuration: the component
# registry gates each component on these variables.
include(${HQ_CONFIG_CMAKE})
include(${HQ_REPO_ROOT}/cmake/esp.cmake)
include(${HQ_REPO_ROOT}/cmake/modules.cmake)

# Discover hq_platform components under src/. The directories come from the
# shared registry; only components enabled in the configuration are offered to
# ESP-IDF.
include(${HQ_REPO_ROOT}/cmake/hq_components.cmake)
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS hq_osal hq_mongoose)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(my_app)
```

`my_app/main/CMakeLists.txt`:

```cmake
idf_component_register(
  SRCS app_main.c
  INCLUDE_DIRS .
  REQUIRES hq_osal
)
```

`my_app/main/app_main.c`:

```c
#include "osal_task.h"

static void my_task(void *arg)
{
    (void)arg;
    for (;;) {
        osal_task_delay_ms(1000);
    }
}

void app_main(void)
{
    osal_task_id_t id;
    osal_task_create(&id, "my_task", my_task, NULL, NULL,
                     4096, 5, NULL);
}
```

Build and flash:

```bash
source $IDF_PATH/export.sh
cd my_app
idf.py set-target esp32
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

To use more components, add their names to the `COMPONENTS` list passed to
`hq_components_esp_dirs()` and to the `REQUIRES` list of your `main` component.

> Note: the CMake example above is a downstream copy of the pattern used by the
> in-tree ESP examples (`examples/esp/osal_demo` is the smallest example).

## Home Assistant integration contract

The Home Assistant profile (`CONFIG_HQ_INTEGRATION_HOMEASSISTANT=y`) is the
supported path for a product that a Home Assistant installation should
discover. The application talks to `hq_integration.h` only; the three contracts
below are what a product has to implement, and each is enforced by a test of
this repository.

### 1. Verified mTLS transport (composition, G1)

`hq_integration_config_t` carries the TLS material of the session:

| Field | Meaning |
| --- | --- |
| `endpoint` | `mqtt://host:port` or `mqtts://host:port` |
| `ca_path` | PEM CA bundle that verifies the broker; **required** for `mqtts://`, **rejected** for `mqtt://` |
| `client_cert_path` / `client_key_path` | PEM client certificate and key for mutual TLS; optional, only valid as a pair |

`hq_integration_init()` composes the transport itself: for an `mqtts://`
endpoint it builds a `mqtt_verified_config_t` and calls
`mqtt_config_apply_verified()`, which turns TLS on, clears skip-verify, resolves
the CA/certificate/key and registers the configuration-owner validation
callback, so every later reconnect is re-validated against the same snapshot.
For an `mqtt://` endpoint it keeps the plaintext setter path and invalidates any
verified snapshot first. A misconfiguration is `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`
and aborts init without leaving a half-applied transport:

* `mqtts://` without a CA — an encrypted but unverified session is not a
  supported mode;
* a half-specified client identity (certificate without key, or the reverse);
* any TLS material on an `mqtt://` endpoint;
* a missing or unreadable certificate file.

There is no `skip_verify`-style knob: the contract can only *raise* a session to
a verified one. The adapter is the single owner of the verified snapshot, so a
product passes its certificate paths instead of applying a verified config
itself (the "external transport owner" composition is a documented reject — see
[docs/archive/0002-ha-product-enablement.md](docs/archive/0002-ha-product-enablement.md)).

### 2. Availability through the broker last will (G2)

`hq_mqtt` exposes a bounded, optional will on the MQTT consumer:

```c
mqtt_will_t will = {
    .topic = "hq/v1/<site>/<id>/availability",
    .payload = "offline",
    .qos = 1,
    .retain = true,
};
mqtt_app_set_will(&will);   /* NULL clears it */
```

The Home Assistant adapter registers exactly that will before the transport
starts, so an unclean loss (power cut, panic, RF loss without a FIN) makes the
broker publish `offline`, retained, on the availability topic — no waiting for
Home Assistant's own availability timeout. A clean `hq_integration_deinit()`
publishes `offline` itself and then clears the will, because the MQTT DISCONNECT
of a clean shutdown suppresses it. The will is consumer state and stays out of
`mqtt_config`/`mqtt_config_snapshot_t`, so the verified-TLS gate compares
exactly what it compared before.

### 3. Dimmable light entity (G3)

The example's entity set (`examples/common/smart_home_entities.h`, passed to the
adapter in `hq_integration_config_t::entities`) describes a dimmable Home Assistant `light` in the
*default* schema, over one state document:

```json
{ "light": { "on": true, "brightness": 42 }, "uptime_ms": 1234, "state": "online" }
```

| Entity | Component | Reads | Commands |
| --- | --- | --- | --- |
| `light` | `light` (dimmable) | `light.on` (`state_value_template`), `light.brightness` (`brightness_value_template`) | `cmd/set_light`, `cmd/set_brightness` |
| `uptime` | `sensor` | `uptime_ms` | — |
| `online` | `binary_sensor` | `state` | — |

`brightness_scale` is the entity's `level_max` (`SMART_HOME_BRIGHTNESS_MAX`, 100), so Home
Assistant converts between its own 0..255 brightness and the device range in
both directions. `on_command_type` stays at Home Assistant's default `last`.
The adapter adds no brightness policy: it forwards both commands to the single
handler and relays the answer on `.../cmd/<name>/res`, so the lamp and its range
belong to the application.

### Using `hq_integration_config_t` from a product (`hq_led_lamp`)

The product composes the adapter exactly once, from the values it already
resolves (its `/cert` store paths), and lets the adapter own the session:

```c
hq_integration_config_t config = { 0 };

config.endpoint          = "mqtts://home-assistance.local:8884";
config.integration_id    = "lamp01";            /* MQTT client id, discovery node id, <id> topic part */
config.credential        = NULL;                /* MQTT password; NULL for an unauthenticated session */
config.device_name       = "Lamp";
config.site_id           = "default";           /* hq/v1/<site>/<id>/... */
config.keepalive_sec     = 30;
config.ca_path           = "/cert/ca.crt";      /* required for mqtts:// */
config.client_cert_path  = "/cert/client.crt";  /* mutual TLS, optional pair */
config.client_key_path   = "/cert/client.key";

if (hq_integration_init(&config) != HQ_INTEGRATION_OK) { /* configuration error */ }

/* HQ_INTEGRATION_ERR_TRANSPORT only means "the session is not up yet", so the
 * subscription is retried on the next application call; any other non-OK
 * result is a programming error. */
result = hq_integration_on_command(on_command, NULL);
if (result != HQ_INTEGRATION_OK && result != HQ_INTEGRATION_ERR_TRANSPORT) {
        /* ... */
}
```

The application then only publishes the state document
(`hq_integration_publish_state()`) and answers `set_light` / `set_brightness` in
its command handler. It does **not** call `mqtt_config_apply_verified()`,
`mqtt_config_set_*()` or `mqtt_app_set_will()` itself: those belong to the
adapter, and a second owner would fight the adapter's snapshot.

The `hq_led_lamp` product plan re-pins its `hq_platform`
submodule to **`1f9cdc7`** (the last commit of this plan's
closeout), and passes the three `/cert` paths above instead of
keeping its own `mqtt_cfg` verified apply for the Home Assistant profile. The
full record — the pinned revision, the run/not-run checks, the deferred OTA
decision and the re-pin instruction — is at the end of
[docs/archive/0002-ha-product-enablement.md](docs/archive/0002-ha-product-enablement.md).

## Configuration

Platform configuration is provided via defconfig files; a profile is a
defconfig and the defconfig is the only place where an image is defined.
The component closure (and every optional feature) follows from the Kconfig
graph, so the same profile source is used on POSIX and ESP-IDF.

| File | Platform | Purpose |
|------|----------|---------|
| `defconfig/posix.defconfig` | Linux / macOS | Full host image: Wi-Fi stack, MQTT, ThingsBoard, provisioning, CLI |
| `defconfig/posix_minimal.defconfig` | Linux / macOS | Same host image with Wi-Fi provisioning disabled |
| `defconfig/posix_provisioning.defconfig` | Linux / macOS | Provisioning-focused host image |
| `defconfig/posix_no_net.defconfig` | Linux / macOS | Production-like core image: no shell, no connectivity |
| `defconfig/posix_core_only.defconfig` | Linux / macOS | Core-only reference image and core unit-test profile |
| `defconfig/esp.defconfig` | ESP32 | Full ESP32 image, provisioning disabled |
| `defconfig/esp_provisioning.defconfig` | ESP32 | ESP32 image with the provisioning portal |
| `defconfig/esp_core_only.defconfig` | ESP32 | ESP32 counterpart of `posix_core_only` |
| `defconfig/smart_home_wifi.defconfig` | ESP32 | Smart-home image of `examples/smart_home_button` (ThingsBoard) |
| `defconfig/smart_home_ha.defconfig` | POSIX | Home Assistant image of `examples/smart_home_ha` (MQTT discovery) |
| `defconfig/smart_home_ha_esp.defconfig` | ESP32 | ESP-IDF twin of `smart_home_ha` |

The complete profile/component matrix is in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

Available config options:

| Option | Values | Description |
|--------|--------|-------------|
| `CONFIG_HQ_PLATFORM_POSIX` | y/n | Enable POSIX backend |
| `CONFIG_HQ_PLATFORM_ESP` | y/n | Enable ESP backend |
| `CONFIG_HQ_CMD` | y/n | Build the `hq_cmd` diagnostic CLI (default `n`) |
| `CONFIG_CMD_ESP_OUTPUT_CONSOLE` | y/n | CMD output via ESP-IDF console UART |
| `CONFIG_CMD_ESP_OUTPUT_UART` | y/n | CMD output via direct UART driver |
| `CONFIG_CMD_ESP_UART_NUM` | 0-2 | UART port for direct UART mode |
| `CONFIG_CMD_ESP_UART_BAUDRATE` | int | UART baudrate for direct UART mode |
| `CONFIG_OSAL_LOG_LEVEL` | 0-3 | OSAL log verbosity |
| `CONFIG_MONGOOSE_LOG_LEVEL` | 0-4 | Mongoose log verbosity |
| `CONFIG_MQTT_APP_MESSAGE_MAX_LEN` | 512-65536 (default `1536`) | Bound of one published/received MQTT message, including the NUL. Defaults to the discovery payload bound `HA_DISCOVERY_PAYLOAD_MAX_BYTES`; a profile may lower it for RAM, but not below the largest document it publishes |

For ESP-IDF settings required by each CMD output mode, see [ESP_UART_Configuration.md](docs/ESP_UART_Configuration.md).

## Verification and CI

The quality gate of the migration is `.github/workflows/build.yml`. It runs
the same commands a developer runs locally:

```bash
# Configuration gate: dependency graph, every profile, core-only tests,
# negative configurations, the core_cli ESP example.
bash scripts/check_profiles.sh

# Dependency architecture only (blocking mode).
.venv/bin/python3 tools/check_deps.py --strict

# Full POSIX unit-test set of the `posix` profile.
cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build
ctest --test-dir build -L unit --output-on-failure

# Broker-backed integration tests (Mosquitto/TLS containers; needs Docker and
# openssl). The test-only TLS material is generated into the gitignored cert/
# directory by scripts/generate_mqtt_test_certs.sh, which the script calls
# itself. Cases whose infrastructure is missing are reported NOT RUN, never as
# a pass.
bash scripts/validate_broker_integration_tests.sh build

# Python tool tests (dependency checker and contract codegen).
.venv/bin/python3 -m pytest tests/tools -q
```

`scripts/check_profiles.sh` builds the ESP profiles only when `IDF_PATH` is
exported and reports them as skipped otherwise. The gate is green in both
modes: `20 passed, 0 failed, 6 skipped` without ESP-IDF, and
`26 passed, 0 failed, 0 skipped` with ESP-IDF v5.5 (`esp32`; the historical 24 plus the two negative configurations added here).

`scripts/validate_broker_integration_tests.sh` is the second half of the
verification of the MQTT/broker contracts and runs the seven broker binaries
against local containers: `mqtt_functional_tests` (TLS broker),
`mqtt_will_broker_tests` (plaintext will), `hq_homeassistant_will_broker_tests`
(HA availability will), `hq_homeassistant_broker_tests` (dimmable light on the
wire), `hq_homeassistant_mtls_broker_tests` (verified mTLS through the adapter,
plus the negative certificate cases), `tb_reconnect_integration_tests` and
`tb_tls_integration_tests`. It is the job
`.github/workflows/thingsboard-posix.yml` runs in CI.

The negative-configuration group (`tests/config_negative/`, run by
`scripts/check_profiles.sh`) covers every forbidden combination of the current
Kconfig tree, including the Home Assistant integration without MQTT and the
out-of-range MQTT message bound:
`two_integrations`, `two_integrations_non_thingsboard`, `mqtt_without_net`,
`integration_without_mqtt`, `homeassistant_without_mqtt`,
`provisioning_without_net_wifi`, `network_without_wifi`,
`eth_backend_without_wifi`, `gate_tls_without_mqtt`,
`gate_sync_without_integration` and `mqtt_message_bound_too_small`.

### Image size report (`core_only` vs `smart_home_wifi`)

`scripts/image_size_report.sh` compares the two reference ESP images produced
by the profile gate: the smallest complete image (`esp_core_only`) and the
smart-home product image (`smart_home_wifi`). The current result on ESP-IDF
v5.5.4, `esp32`:

| Profile | Image | Size |
| ------- | ----- | ---- |
| `esp_core_only` | `hq_platform.bin` | **229 984 B** (224.6 KiB) |
| `smart_home_wifi` | `hq_platform.bin` | **995 968 B** (972.6 KiB) |
| Delta | `smart_home_wifi` - `esp_core_only` | **765 984 B** (748.0 KiB, 4.33x) |

The smart-home image carries the connectivity stack, the MQTT client, the
provisioning portal and the ThingsBoard integration; the core-only image
carries the platform core and the diagnostic CLI. The recorded numbers and the
per-profile build/test counts are in
[docs/archive/MIGRATION_BASELINE.md](docs/archive/MIGRATION_BASELINE.md).

## Documentation

- [ARCHITECTURE.md](docs/ARCHITECTURE.md) - Layer tree, dependency matrix and profiles
- [HQ_PLATFORM_BUILD_SYSTEM.md](docs/HQ_PLATFORM_BUILD_SYSTEM.md) - Build system details
- [KCONFIG_GUIDE.md](docs/KCONFIG_GUIDE.md) - Kconfig and defconfig guide
- [MIGRATION_PLAN.md](docs/archive/MIGRATION_PLAN.md) - Migration plan and decisions
- [MIGRATION_BASELINE.md](docs/archive/MIGRATION_BASELINE.md) - Recorded build and test baselines (final M6 numbers)
- [CONTRACTS.md](docs/CONTRACTS.md) - Device contracts, MQTT AsyncAPI schema and code generation
- [DEVICE_INFO.md](docs/DEVICE_INFO.md) - Device-info and manufacturing JSON documents
- [SECURE_BOOT_AND_OTA_ARCHITECTURE.md](docs/SECURE_BOOT_AND_OTA_ARCHITECTURE.md) - Secure boot, OTA slots and rollback
- [ESP_UART_Configuration.md](docs/ESP_UART_Configuration.md) - ESP CMD output configuration
- [HQ_CMD.md](docs/HQ_CMD.md) - hq_cmd: configuration-driven diagnostic command line
- [WIFI_LOGGING_POLICY.md](docs/WIFI_LOGGING_POLICY.md) - Wi-Fi logging policy
- [docs/adr/](docs/adr/README.md) - Architecture decision records of this repository (0002: Home Assistant product enablement)
