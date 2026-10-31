# HQ Platform Build System Specification

## 1. Scope and naming

- Main project name: **hq_platform**.
- `hq_osal` is **not** the main project. It is one component under `src/`.
- Every component name carries the `hq_` prefix (see Section 16).
- Build tool: CMake (minimum version **3.16**).
- C language standard: **C99** (`-std=c99`).
- Use file name `CMakeLists.txt` (not `CMakeFile.txt`).
- Static library naming convention: `hq_<component>` — identical to the
  component name (e.g. `hq_osal`, `hq_wifi`, `hq_thingsboard`).

## 2. Target directory structure

```text
hq_platform/
├─ CMakeLists.txt
├─ Kconfig
├─ defconfig/
│  ├─ posix.defconfig
│  └─ esp.defconfig
├─ cmake/
│  ├─ posix.cmake
│  ├─ esp.cmake
│  └─ hq_components.cmake      # single source of truth for the component list
├─ src/
│  ├─ CMakeLists.txt
│  ├─ core/
│  │  └─ hq_osal/
│  │     ├─ CMakeLists.txt
│  │     ├─ Kconfig
│  │     ├─ include/
│  │     ├─ common/
│  │     ├─ posix/
│  │     └─ esp/
│  └─ <layer>/<hq_component>/
│     ├─ CMakeLists.txt
│     └─ ...
├─ tests/
│  └─ CMakeLists.txt
└─ examples/
   └─ CMakeLists.txt
```

## 3. Platform selection

Platform selection comes from Kconfig with exactly one enabled symbol:

- `CONFIG_HQ_PLATFORM_POSIX`
- `CONFIG_HQ_PLATFORM_ESP`

Rules:

1. If both are enabled -> configure error.
2. If both are disabled -> configure error.
3. Exactly one platform must be active per build.

CMake dispatch:

- `CONFIG_HQ_PLATFORM_POSIX` -> `include(cmake/posix.cmake)`
- `CONFIG_HQ_PLATFORM_ESP` -> `include(cmake/esp.cmake)`

## 4. Root CMakeLists.txt contract

Top-level responsibilities:

1. Set project + language standard (C99).
2. Set `cmake_minimum_required(VERSION 3.16)`.
3. Load configuration from defconfig/Kconfig-generated config.
4. Select platform and include corresponding file from `cmake/`.
5. Add subdirectories:
   - always: `src/`
   - optional: `tests/`, `examples/` using options
6. Define top-level integration target if needed (for host app or aggregate link).

Rules:

- The Kconfig configuration (`cmake/configure.cmake` + the generated
  `hq_config.cmake`) is loaded **before** any configuration-dependent logic:
  platform validation, component registration and the ESP-IDF component list
  all read it.
- The component list is never written in this file. It is declared once in
  `cmake/hq_components.cmake` (§15). Under ESP-IDF the root project derives
  `EXTRA_COMPONENT_DIRS` from that registry
  (`hq_components_esp_dirs()`); nothing else is added to it.

Recommended root options:

- `HQ_BUILD_TESTS` (default `OFF`)
- `HQ_BUILD_EXAMPLES` (default `OFF`)

## 5. Per-directory CMakeLists.txt contract

Every component directory under `src/` must define:

- source files
- public include directories
- private include directories
- public dependencies
- private dependencies

Keep this contract identical across all components to avoid build drift.

## 6. Component policy (src)

- Each component in `src/` builds as a static library.
- The component name (ESP-IDF component name == POSIX library target) is the
  directory basename and always carries the `hq_` prefix.
- `hq_osal` implementation split:
  - `src/core/hq_osal/` for platform-independent code
  - `src/core/hq_osal/posix/` for POSIX backend
  - `src/core/hq_osal/esp/` for ESP backend
- Only the selected backend sources are compiled.

## 7. Header visibility and dependencies

- Public headers exposed from `include/`.
- Internal/platform headers stay private to the component.
- For normal CMake targets:
  - use `PUBLIC` for API-level include dirs/dependencies
  - use `PRIVATE` for implementation-only include dirs/dependencies

For ESP-IDF components:

- `REQUIRES`: dependencies visible through public headers
- `PRIV_REQUIRES`: dependencies used only in component sources

## 8. Kconfig and defconfig integration

Required files:

- Top-level `Kconfig` with platform symbols
- Example defaults in `defconfig/posix.defconfig` and `defconfig/esp.defconfig`

Document and enforce:

1. Config values are exposed to C/C++ via a generated header file `hq_config.h`.
   - CMake generates this header from Kconfig output during configure step.
   - All source files that need config symbols include `hq_config.h`.
2. Precedence order: CLI cache variables override defconfig defaults.
3. Mapping between Kconfig symbols and CMake decisions:
   - `CONFIG_HQ_PLATFORM_POSIX` → `include(cmake/posix.cmake)`
   - `CONFIG_HQ_PLATFORM_ESP` → `include(cmake/esp.cmake)`
   - `CONFIG_OSAL_LOG_LEVEL` → passed as `-DOSAL_LOG_LEVEL=...` compile definition to `hq_osal` target.

## 9. Third-party libraries

### 9.1 Plain CMake libraries

Use standard CMake flow:

```cmake
add_subdirectory(foo)
target_link_libraries(hq_osal PUBLIC foo)
```

If supported by library options, disable unneeded parts:

```cmake
set(FOO_BUILD_STATIC OFF)
set(FOO_BUILD_TESTS OFF)
```

### 9.2 ESP-IDF-aware libraries

Allow linking to IDF component targets when building under ESP:

```cmake
if(ESP_PLATFORM)
  target_link_libraries(foo PRIVATE idf::spi_flash)
endif()
```

### 9.3 ESP-IDF component registration

When building as an ESP-IDF component, use `idf_component_register()` instead of `add_library()`:

```cmake
idf_component_register(SRCS "foo.c" "bar.c"
                       INCLUDE_DIRS "include"
                       REQUIRES mbedtls
                       PRIV_REQUIRES console spiffs)
```

Rules:
- `REQUIRES`: components whose headers appear in **public** headers of this component.
- `PRIV_REQUIRES`: components whose headers appear only in **source files**.
- `REQUIRES` / `PRIV_REQUIRES` values must NOT depend on `CONFIG_xxx` macros (requirements are expanded before configuration is loaded). Source file lists and include paths CAN depend on config.

## 10. Tests and examples

- `tests/` and `examples/` each have their own `CMakeLists.txt`.
- Build controlled by options:
  - `HQ_BUILD_TESTS`
  - `HQ_BUILD_EXAMPLES`
- Expected scope:
  - POSIX: host-native test execution
  - ESP: integrated through ESP-IDF build flow

## 11. Common failure cases to prevent

1. Using global include/compile flags instead of target-based properties.
2. Wrong `PUBLIC`/`PRIVATE` causing missing transitive includes.
3. Compiling both `src/core/hq_osal/posix/*` and `src/core/hq_osal/esp/*` in one build.
4. Relative include paths that break when called from subdirectories.
5. Silent fallback when platform is unset (must be fatal at configure time).

## 12. Minimal acceptance criteria

1. Fresh clone builds POSIX with one documented configure/build command.
2. Fresh ESP-IDF integration builds `hq_platform` with ESP backend selected.
3. Exactly one platform backend is compiled per build.
4. Every directory listed in Section 2 has a `CMakeLists.txt` with clear target/dependency rules.

## 13. Build commands

### POSIX build

```bash
# Configure (using POSIX defconfig)
cmake -B build -DCMAKE_TOOLCHAIN_FILE= -DHQ_DEFCONFIG=defconfig/posix.defconfig

# Build
cmake --build build
```

### ESP-IDF build

```bash
# From ESP-IDF project that includes hq_platform as a component
idf.py set-target esp32
idf.py build
```

## 14. Header include guard policy

All generated header files must use traditional include guards (not `#pragma once`), following the pattern:

```c
#ifndef OSAL_<MODULE>_H
#define OSAL_<MODULE>_H

/* ... */

#endif /* OSAL_<MODULE>_H */
```

Examples:
- `osal_task.h` → `OSAL_TASK_H`
- `osal_common_type.h` → `OSAL_COMMON_TYPE_H`
- `osal_impl_task.h` → `OSAL_IMPL_TASK_H`

## 15. Component selection (Kconfig-gated registration)

### 15.1 Mechanism

`cmake/hq_components.cmake` is the **single source of truth** for the
component list. Every component is declared exactly once, together with the
Kconfig symbol that enables it:

```cmake
hq_register_component(hq_osal             DIR src/core/hq_osal              SYMBOL HQ_OSAL)
hq_register_component(hq_hal              DIR src/hal/hq_hal                SYMBOL HQ_HAL)
hq_register_component(hq_wifi             DIR src/connectivity/hq_wifi     SYMBOL HQ_WIFI)
hq_register_component(hq_wifi_provisioning DIR src/connectivity/hq_wifi_provisioning SYMBOL HQ_WIFI_PROVISIONING)
```

Arguments:

- `DIR` — component directory for the host/POSIX tree (repository-root
  relative).
- `ESP_DIR` — ESP-IDF entry directory, declared only when the ESP component
  name differs from the host directory name (`src/hal/hq_hal` exists because
  ESP-IDF derives the component name from the directory basename and a
  `src/hal` component would shadow the framework `hal` component).
- `SYMBOL` — the Kconfig symbol that enables the component.

The gate is evaluated from the generated configuration: a component is
registered only when `CONFIG_<SYMBOL>` is `ON` in the `hq_config.cmake`
fragment produced by `cmake/configure.cmake`. A disabled component is absent
from the build on every target:

| Target | What "register" means | Disabled component |
| ------ | --------------------- | ------------------ |
| Host/POSIX (`src/CMakeLists.txt`) | `hq_register_component()` calls `add_subdirectory()` immediately | the subdirectory is never added: no target, no source file, no include path |
| ESP-IDF (root project and every example) | `hq_components_esp_dirs()` returns the enabled component directories, the project uses them as `EXTRA_COMPONENT_DIRS` | the directory is never offered to ESP-IDF, so the component's `CMakeLists.txt` (and its `idf_component_register()`) is never executed |

Consequences:

1. `src/CMakeLists.txt` contains **no** component list — it only includes
   `cmake/hq_components.cmake`.
2. `EXTRA_COMPONENT_DIRS` is derived from the same registry, so the POSIX tree
   and the ESP-IDF tree are driven by one list; no component directory string
   is repeated anywhere else in the repository.
3. An ESP-IDF project that needs only part of the platform names the
   *components* it uses instead of directories:

   ```cmake
   include(${HQ_REPO_ROOT}/cmake/hq_components.cmake)
   hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS hq_osal hq_mongoose hq_wifi hq_wifi_provisioning)
   set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})
   ```

   The names are resolved through the registry, so directories stay in one
   place, and naming a component that the current configuration disables is a
   fatal configure error (the requesting project cannot work without it).
4. Order of includes is mandatory: `cmake/configure.cmake` and the generated
   `hq_config.cmake` must be included **before** `cmake/hq_components.cmake`.
   A missing configuration, a duplicate component declaration, or a component
   gated by a symbol that does not exist in the Kconfig tree aborts the
   configure step with a `FATAL_ERROR`.
5. The configure log lists the resulting component set, so the selection is
   verifiable without inspecting the build tree:

   ```text
   -- Components enabled:  hq_osal;hq_hal;hq_storage;hq_app_services;hq_input;hq_wifi;hq_mongoose;hq_mqtt;hq_ota_http;hq_net;hq_thingsboard;hq_cmd
   -- Components disabled: hq_wifi_provisioning
   ```

6. Consumers of a disabled component follow the same gate: the ThingsBoard
   test targets and the `examples/posix` demos (`osal_demo`, `cmd_demo`,
   `iot_device_template`, `mqtt_demo`, `thingboard_*`, `wifi_provisioning_demo`)
   are each wrapped in the symbol of the component they exercise, and every
   ESP example requests its components explicitly through the registry.

### 15.2 ESP-IDF: "skip" versus "empty registration" (experimental result)

ESP-IDF component discovery runs **before** the framework configuration pass,
so a component directory cannot decide on its own whether it should exist. Two
candidate methods were evaluated on ESP-IDF v5.5:

**A. Register the component as empty** — keep the directory in
`EXTRA_COMPONENT_DIRS` and call `idf_component_register()` without sources
when the symbol is disabled. Measured behaviour:

- `idf_component_register()` without `SRCS` is accepted: ESP-IDF creates an
  `INTERFACE` library (`COMPONENT_TYPE CONFIG_ONLY`) and compiles no object
  file — verified with a scratch component that had a `.c` file in its
  directory: the file was not compiled, only an empty component directory was
  created under `build/esp-idf/<component>`.
- However, the obvious way to gate it —

  ```cmake
  if(CONFIG_HQ_X)
    idf_component_register(SRCS ... REQUIRES ...)
  else()
    idf_component_register()
  endif()
  ```

  is **broken**, and it breaks the *enabled* case. ESP-IDF collects
  `REQUIRES`/`PRIV_REQUIRES` in an early expansion pass that runs each
  component's `CMakeLists.txt` in a separate CMake script instance
  (`tools/cmake/scripts/component_get_requirements.cmake`). Project-level
  variables such as the generated `CONFIG_*` values do not exist in that
  instance, so the gate always takes the `else()` branch there: the component
  is recorded with **no** requirements, while the build pass then registers the
  real sources. The resulting build fails with

  ```text
  Compilation failed because gated_comp.h (in "gated_comp" component) includes
  driver/gpio.h, provided by esp_driver_gpio component(s).
  However, esp_driver_gpio component(s) is not in the requirements list of "gated_comp".
  ```

  Making method A work would require every component's `CMakeLists.txt` to gate
  only `SRCS` (never `REQUIRES`/`PRIV_REQUIRES`/`INCLUDE_DIRS`) — one more
  duplicated gate per component, with a silent failure mode when a gate is
  forgotten.

**B. Skip the component** — the directory of a disabled component is not
placed in `EXTRA_COMPONENT_DIRS`, so ESP-IDF never reads its
`CMakeLists.txt`. Measured behaviour: the component has no CMakeLists run, no
target, no sources, and does not appear in the ESP-IDF component list
(`-- Components: ...`); builds of `examples/esp/wifi_provisioning_demo`
(provisioning enabled) and of the skipped-component configurations are
unaffected.

**Chosen method: B (skip).** A single gate in `cmake/hq_components.cmake`
covers both build trees, the disabled component disappears completely (source
files *and* target, which is what the component checklist asks for), and no
component `CMakeLists.txt` needs its own gate. The requirement that an enabled
component may only reference enabled components is guaranteed by the Kconfig
`depends on` graph; a violation is reported at configure time by ESP-IDF
(`Failed to resolve component '...'`) or by the registry itself, never at link
time.

### 15.3 Verification

POSIX: configure a defconfig with `CONFIG_HQ_INTEGRATION_NONE=y` (the
`HQ_INTEGRATION` choice disables the ThingsBoard component) and
`# CONFIG_HQ_WIFI_PROVISIONING is not set`, then compare the target lists.
`HQ_CMD` no longer depends on any module: the CLI keeps building, and only the
commands of the disabled modules (`hq_wifi`, `hq_mqtt`, `hq_thingsboard`) leave the image (see
`docs/HQ_CMD.md`):

```bash
cmake -B build_notb -DHQ_DEFCONFIG=<that defconfig> -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_notb
cmake --build build_notb --target help | sort > targets_notb.txt
ls build_notb/src        # no hq_thingsboard/, no hq_wifi_provisioning/
grep -r "/hq_thingsboard/\|/hq_wifi_provisioning/" build_notb --include=build.make   # no match
```

The target list difference against the full `posix` profile contains exactly
the ThingsBoard and provisioning artefacts (`hq_thingsboard`,
`hq_wifi_provisioning`, `tb_tests`, `tb_*_integration_tests`,
`thingboard_*_demo`, `wifi_*_tests`, `wifi_provisioning_demo`, …).

ESP-IDF: the same defconfig change is enough. Measured on an ESP example
project that requests every enabled component (`hq_components_esp_dirs()` with
no `COMPONENTS`): the configure log reports
`-- Components disabled: hq_thingsboard;hq_cmd;hq_wifi_provisioning`, and the
generated `build.ninja` contains no reference to
`hq_platform/src/integrations/hq_thingsboard` or
`hq_platform/src/connectivity/hq_wifi_provisioning` — only the enabled
component directories.
Because every hq_platform component carries the `hq_` prefix (Section 16), a
component name never collides with a framework component any more: before the
rename, `wifi_provisioning` also named a component shipped with ESP-IDF
(`$IDF_PATH/components/wifi_provisioning`), so a *name* lookup could not tell
the two apart and the check had to compare component paths.

## 16. Component naming (`hq_` prefix)

Every component of this repository carries the `hq_` prefix, and the prefix is
the *component* name, not only the POSIX target name. One name is used
everywhere:

| Where | Value |
| ----- | ----- |
| component directory | `src/<layer>/<name>` (basename == component name) |
| ESP-IDF component name | `<name>` (derived from the directory basename) |
| POSIX library target | `<name>` (`add_library(<name> STATIC ...)`) |
| POSIX `target_link_libraries` | `<name>` |
| `REQUIRES` / `PRIV_REQUIRES` | `<name>` |
| `tools/layers.yml`, `tools/check_deps.py` | `<name>` |
| Kconfig symbol (unchanged) | `HQ_<NAME>` |

### 16.1 Rename (migration stage M3)

| Before | After |
| ------ | ----- |
| `osal` (`src/osal`) | `hq_osal` (`src/core/hq_osal`) |
| `wifi` (`src/wifi`) | `hq_wifi` (`src/connectivity/hq_wifi`) |
| `wifi_provisioning` (`src/wifi_provisioning`) | `hq_wifi_provisioning` (`src/connectivity/hq_wifi_provisioning`) |
| `thingsboard` (`src/thingsboard`) | `hq_thingsboard` (`src/integrations/hq_thingsboard`) |
| `mongoose` | already `hq_mongoose` — unchanged |
| `cmd` | already `hq_cmd` (done in an earlier stage) |

The directory part of the table is the layer layout of the target
architecture (`docs/MIGRATION_PLAN.md` section 3) applied in the same stage.

The Kconfig symbols are **not** renamed: `HQ_OSAL`, `HQ_WIFI`,
`HQ_WIFI_PROVISIONING` and `HQ_THINGSBOARD` stay as they are (they are
configuration API, not component names), and `defconfig/` files are therefore
untouched apart from comments.

Public header file names are unchanged: no header is renamed, so no `#include`
directive changes. `hq_osal` publishes `osal_*.h`, `hq_wifi` publishes
`wifi_*.h`, `hq_thingsboard` publishes `tb_*.h`; the include directories are
unchanged (a component's `include/` or its root directory), only the component
that owns them is renamed.

### 16.2 Decisions and risk assessment

Each rename was checked against the components shipped with ESP-IDF
(`$IDF_PATH/components`) and against the component registry:

* `osal` — no framework component of that name. Renamed.
* `wifi` — no framework component of that name (`esp_wifi` is the framework
  one). Renamed.
* `thingsboard` — no framework component of that name. Renamed.
* `wifi_provisioning` — **collides** with `$IDF_PATH/components/wifi_provisioning`.
  So far the hq_platform component of that name shadowed the framework one,
  which is why Section 15.3 had to identify components by path instead of by
  name. The rename removes the collision, so this is the *low-risk* direction,
  not a reason to keep the old name. Renamed.
* `mongoose` — already carries the prefix. Unchanged.
* `hq_hal` — already carries the prefix (`src/hal/hq_hal`); see Section 15.1
  for why it must not be `hal`. Unchanged.

No component kept a prefix-less name, so no exception has to be recorded here.
Since the project has no products and no releases, no alias, shim or
deprecation path is provided for the old names: no build description, script,
test or documentation of the current tree uses them any more. The only file
that still shows them is `docs/MIGRATION_BASELINE.md`, a snapshot of the
measurements taken before the migration started, which is kept unchanged as a
historical record.
