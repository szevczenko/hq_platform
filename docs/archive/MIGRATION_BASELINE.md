# Migration baseline (M0 / TASK-004) and post-M2/M3 state

Reference results of the POSIX profiles, the unit-test suite, the size of the
`osal_tests` binary and the `tools/check_deps.py` report, recorded **before**
the structural changes of the migration (M0 exit criterion: *"baseline
zielony"*, see `docs/archive/MIGRATION_PLAN.md`, section 4). The later sections record
the same checks after the M2 decoupling stage, the M3 move/rename stage
(TASK-017, TASK-018) and, in the **Final state (M6 / TASK-026)** section, the
completed layering, the example projects and the image size report of the
layout documented in `docs/ARCHITECTURE.md`.

Every number below was produced on this tree with the commands listed next to
it; re-running them reproduces the stated results.

The second part of this document (**Post-M2 state**) records the same checks
after the decoupling stage (M2, TASK-009 … TASK-016), when the dependency
graph reaches zero violations and the checker runs in blocking mode.

## Environment

| Item | Value |
| --- | --- |
| Git commit | `3347ce4` (branch `migration`, last commit before TASK-004) |
| Host | `Linux 7.2.10-200.fc44.x86_64` |
| Compiler | `cc (GCC) 16.2.1 20260819 (Red Hat 16.2.1-2)` |
| CMake / CTest | 4.3.0 / 4.3.0 |
| Python | 3.12.14 (`.venv`), `kconfiglib` 14.1.0, `pyyaml` 6.0.3 |

The repository venv provides the Kconfig tooling (`genconfig`) and PyYAML for
`tools/check_deps.py`:

```bash
cd /home/dima/projects/hq_workspace/hq_platform
uv pip install --python .venv/bin/python3 -r pyproject.toml
```

All CMake invocations pass `-DPYTHON="$PWD/.venv/bin/python3"` so that
`cmake/configure.cmake` uses the interpreter that has `kconfiglib` installed.

## Builds

Generous parallelism (`-j 24`) is only a speed detail; the results do not
depend on it.

### `posix`

```bash
cd /home/dima/projects/hq_workspace/hq_platform
cmake -S . -B build_baseline_posix -DPYTHON="$PWD/.venv/bin/python3" \
  -DHQ_DEFCONFIG=defconfig/posix.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_baseline_posix -j 24
```

Result: configure `0`, build `0`, **73** targets built, **0** compiler
warnings.

### `posix_minimal`

```bash
cd /home/dima/projects/hq_workspace/hq_platform
cmake -S . -B build_baseline_posix_minimal -DPYTHON="$PWD/.venv/bin/python3" \
  -DHQ_DEFCONFIG=defconfig/posix_minimal.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_baseline_posix_minimal -j 24
```

Result: configure `0`, build `0`, **55** targets built, **0** compiler
warnings. (`posix_minimal` disables `CONFIG_HQ_WIFI_PROVISIONING`, so the
provisioning-only targets are not built.)

### `posix_provisioning`

```bash
cd /home/dima/projects/hq_workspace/hq_platform
cmake -S . -B build_baseline_posix_provisioning -DPYTHON="$PWD/.venv/bin/python3" \
  -DHQ_DEFCONFIG=defconfig/posix_provisioning.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_baseline_posix_provisioning -j 24
```

Result: configure `0`, build `0`, **73** targets built, **0** compiler
warnings.

## Unit tests (`ctest -L unit`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
ctest --test-dir build_baseline_posix -L unit --output-on-failure
```

Result: **30 / 30 tests passed, 0 failed**; total wall time **59.64 s**
(second run on the same tree: 30/30, 59.27 s — the pass/fail counts are stable,
the wall time varies by a few hundred milliseconds).

Label time summary (from the same run):

```text
app_services         =   0.00 sec*proc (1 test)
hal                  =   0.01 sec*proc (7 tests)
mongoose             =   3.27 sec*proc (4 tests)
mqtt                 =   4.51 sec*proc (2 tests)
osal                 =   2.41 sec*proc (1 test)
platform             =   0.00 sec*proc (1 test)
thingsboard          =   1.55 sec*proc (1 test)
unit                 =  59.63 sec*proc (30 tests)
wifi                 =  33.29 sec*proc (2 tests)
wifi_provisioning    =  14.58 sec*proc (12 tests)
```

Slower individual tests (useful as a hang reference): `wifi_tests` 25.97 s,
`osal_tests` 2.31 s, `wifi_provisioning_fallback_flow_tests` 4.93 s.

## `osal_tests` binary size

```bash
cd /home/dima/projects/hq_workspace/hq_platform
stat -c%s build_baseline_posix/tests/osal_tests
size build_baseline_posix/tests/osal_tests
```

Result:

| Metric | Value |
| --- | --- |
| File size | **170 952 B** (168 KiB) |
| `text` | 132 096 B |
| `data` | 1 456 B |
| `bss` | 36 256 B |
| `dec` | 169 808 B |

The binary is identical in size in the `posix_minimal` and
`posix_provisioning` build trees (170 952 B each).

## Dependency report (`tools/check_deps.py --report`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
.venv/bin/python3 tools/check_deps.py --report
```

Result: exit code `0` (report mode never fails). Graph: 11 components, 18
dependency edges. **Total: 5 violations.**

| Rule | Count |
| --- | --- |
| Cycles | 1 |
| Undeclared includes | 0 |
| Layer violations | 4 |
| Warnings (component missing from `tools/layers.yml`) | 0 |
| **Total** | **5** |

Full output:

```text
hq_platform dependency check
root: /home/dima/projects/hq_workspace/hq_platform
components: cmd, hq_app_services, hq_hal, hq_input, hq_net, hq_storage, mongoose, osal, thingsboard, wifi, wifi_provisioning
dependency edges: 18

Cycles (1):
  - mongoose -> osal -> mongoose

Undeclared includes (0):
  none

Layer violations (4):
  - cmd -> mongoose: layer 'tools' may not depend on layer 'connectivity'
  - cmd -> thingsboard: layer 'tools' may not depend on layer 'integrations'
  - cmd -> wifi: layer 'tools' may not depend on layer 'connectivity'
  - osal -> mongoose: layer 'core' may not depend on layer 'connectivity'

Warnings (0):
  none

Report mode: 5 violation(s) found (exit 0; use --strict to fail).
```

These five violations are the expected starting point: M2 of the migration
plan removes the `osal -> mongoose` dependency and the direct `cmd ->
{wifi, mongoose, thingsboard}` registrations; the checker then switches to
`--strict` (zero violations) as the M2 exit criterion.

## Summary (M0 baseline)

| Check | Result |
| --- | --- |
| `posix` build | success, 73 targets, 0 warnings |
| `posix_minimal` build | success, 55 targets, 0 warnings |
| `posix_provisioning` build | success, 73 targets, 0 warnings |
| `ctest -L unit` | 30/30 passed, 0 failed, ~59 s |
| `osal_tests` size | 170 952 B |
| `check_deps.py --report` | 5 violations (1 cycle, 0 undeclared includes, 4 layer violations, 0 warnings) |

---

# Post-M2 state (TASK-016)

The same checks after the decoupling stage (M2 = TASK-009 … TASK-016). Two
things changed compared with the M0 baseline:

* `tools/check_deps.py` runs in **blocking mode** (`--strict`): in
  `scripts/check_profiles.sh` and in CI (`.github/workflows/build.yml`, job
  `dependency-graph`). The report is empty — zero cycles, zero undeclared
  includes, zero layer violations.
* The two core-only profiles exist and are part of the gate:
  `defconfig/posix_core_only.defconfig` and `defconfig/esp_core_only.defconfig`
  contain the platform core (`osal`, `hq_storage`, `hq_app_services`, `hq_hal`,
  `hq_input`) plus the diagnostic CLI (`hq_cmd`) and **no connectivity
  component at all** (no `wifi`, no `mongoose`, no `hq_net`, no `hq_mqtt`, no
  `hq_ota_http`, no `wifi_provisioning`, `HQ_INTEGRATION_NONE`). The only other
  enabled component is the header-only `hq_integration` contract
  (`HQ_INTEGRATION_API`, a non-prompt symbol): it publishes
  `hq_integration.h`, adds no code and no dependency.

## Environment

| Item | Value |
| --- | --- |
| Git commit | `b2132c9` (branch `migration`, last commit before TASK-016) |
| Host | `Linux 7.2.10-200.fc44.x86_64` |
| Compiler | `cc (GCC) 16.2.1 20260819 (Red Hat 16.2.1-2)` |
| CMake / CTest | 4.3.0 / 4.3.0 |
| Python | 3.12.14 (`.venv`), `kconfiglib` 14.1.0, `pyyaml` 6.0.3 |
| ESP-IDF | v5.5 (`/home/dima/projects/esp-idf`), target `esp32` |

## Dependency graph (`tools/check_deps.py --strict`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
.venv/bin/python3 tools/check_deps.py --strict
```

Result: exit code `0`. Graph: **14** components, **23** dependency edges,
**0 violations**.

```text
hq_platform dependency check
root: /home/dima/projects/hq_workspace/hq_platform
components: hq_app_services, hq_cmd, hq_hal, hq_input, hq_integration, hq_mqtt, hq_net, hq_ota_http, hq_storage, mongoose, osal, thingsboard, wifi, wifi_provisioning
dependency edges: 23

Cycles (0):
  none

Undeclared includes (0):
  none

Layer violations (0):
  none

Warnings (0):
  none

Strict mode: no violations.
```

Compared with the M0 baseline the `osal -> mongoose` edge and the direct
`cmd -> {wifi, mongoose, thingsboard}` edges are gone (`hq_ota_http` and
`hq_mqtt` were extracted in TASK-009 … TASK-015, `hq_cmd` registers the module
commands through providers). The five baseline violations are resolved, so the
checker is a gate and not a report.

## Configuration gate (`scripts/check_profiles.sh`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
bash scripts/check_profiles.sh                    # POSIX profiles + negative tests
IDF_PATH=/home/dima/projects/esp-idf bash scripts/check_profiles.sh   # + ESP profiles
```

Result: **16 passed, 0 failed, 3 skipped** without `IDF_PATH` (the three ESP
profiles are skipped, never reported as passed); with `IDF_PATH` exported the
same run reports **19 passed, 0 failed, 0 skipped**, `esp_core_only` and
`esp_provisioning` included.

```text
Dependency graph (tools/check_deps.py --strict):
  [ OK ] no cycles, no undeclared includes, no layer violations
Profiles (defconfig):
  [SKIP] esp_core_only.defconfig (IDF_PATH is not set)
  [SKIP] esp.defconfig (IDF_PATH is not set)
  [SKIP] esp_provisioning.defconfig (IDF_PATH is not set)
  [ OK ] posix profile posix_core_only.defconfig
  [ OK ] core tests posix_core_only.defconfig
  [ OK ] posix profile posix.defconfig
  [ OK ] posix profile posix_minimal.defconfig
  [ OK ] posix profile posix_no_net.defconfig
  [ OK ] posix profile posix_provisioning.defconfig
Negative configuration tests (tests/config_negative):
  [ OK ] negative test eth_backend_without_wifi rejected with the expected message
  [ OK ] negative test gate_sync_without_integration rejected with the expected message
  [ OK ] negative test gate_tls_without_mqtt rejected with the expected message
  [ OK ] negative test integration_without_mqtt rejected with the expected message
  [ OK ] negative test mqtt_without_net rejected with the expected message
  [ OK ] negative test network_without_wifi rejected with the expected message
  [ OK ] negative test provisioning_without_net_wifi rejected with the expected message
  [ OK ] negative test two_integrations rejected with the expected message
  [ OK ] negative test two_integrations_non_thingsboard rejected with the expected message

16 passed, 0 failed, 3 skipped
```

Per-profile builds (POSIX, `-DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON`,
same flags as the gate):

| Profile | Targets built | Compiler warnings |
| --- | --- | --- |
| `posix` | 81 | 0 |
| `posix_minimal` | 63 | 0 |
| `posix_provisioning` | 81 | 0 |
| `posix_no_net` | 20 | 0 |
| `posix_core_only` | 22 | 0 |

The counts are higher than in the M0 baseline because M2 added components and
their tests (`hq_ota_http`, `hq_mqtt`, `hq_net`, the `hq_app_services` state
machine tests); `posix_core_only` builds a fraction of that.

## Core-only profile: components, core tests, ESP build

`posix_core_only` / `esp_core_only` resolve to exactly the core components:

```text
-- Components enabled:  osal;hq_hal;hq_storage;hq_app_services;hq_input;hq_integration;hq_cmd
-- Components disabled: wifi;mongoose;hq_mqtt;hq_ota_http;hq_net;thingsboard;wifi_provisioning
```

The gate runs the unit tests of every `*_core_only` profile after the build
(`ctest -L unit` on that build tree — because the profile enables no other
component, that is exactly the core test set):

```bash
cd /home/dima/projects/hq_workspace/hq_platform
ctest --test-dir build_profiles/posix_core_only -L unit --output-on-failure
```

Result: **12 / 12 tests passed, 0 failed**, total wall time **2.37 s**.

```text
app_services    =   0.00 sec*proc (4 tests)
hal             =   0.00 sec*proc (7 tests)
osal            =   2.31 sec*proc (1 test)
platform        =   0.00 sec*proc (4 tests)
unit            =   2.32 sec*proc (12 tests)
```

`osal_tests` in the core-only tree is still 170 952 B (`text` 132 096 B,
`data` 1 456 B, `bss` 36 256 B) — the OSAL test binary does not depend on the
network stack.

The ESP counterpart builds with the root ESP-IDF project:

```bash
source /home/dima/projects/esp-idf/export.sh
cd /home/dima/projects/hq_workspace/hq_platform
HQ_DEFCONFIG="$PWD/defconfig/esp_core_only.defconfig" IDF_TARGET=esp32 \
  idf.py -C "$PWD" -B "$PWD/build_profiles/esp_core_only" \
    -D SDKCONFIG="$PWD/build_profiles/esp_core_only/sdkconfig" build
```

Result: build `0`, `hq_platform.bin` **229 968 B** (0x38250), 78 % of the
smallest application partition free. The ESP build contains exactly the six
`hq_` libraries of the profile — `libosal.a`, `libhq_hal.a`, `libhq_storage.a`,
`libhq_app_services.a`, `libhq_input.a`, `libhq_cmd.a` — and no
`libthingsboard.a`, `libwifi*.a`, `libmongoose*.a`, `libhq_mqtt*.a`,
`libhq_net*.a` or `libhq_ota_http*.a`.

## Unit tests of the full `posix` profile

```bash
cd /home/dima/projects/hq_workspace/hq_platform
ctest --test-dir build -L unit --output-on-failure
```

Result: **36 / 36 tests passed, 0 failed**, total wall time **59.41 s** (M0
baseline: 30 tests). The six additional tests are the ones M2 introduced
(`hq_app_services` state machine and heartbeat variants, `hq_net` API,
`hq_ota_http`, the second ThingsBoard test, the provisioning demo smoke test).

## Summary (post-M2)

| Check | Result |
| --- | --- |
| `check_deps.py --strict` | exit `0`, 0 violations (14 components, 23 edges) |
| `scripts/check_profiles.sh` | 16 passed, 0 failed, 3 skipped (no `IDF_PATH`); 19 passed, 0 failed, 0 skipped with `IDF_PATH` |
| `posix_core_only` build | success, 22 targets, 0 warnings |
| `posix_core_only` core tests | 12/12 passed, ~2.4 s |
| `esp_core_only` build | success, `hq_platform.bin` 229 968 B |
| `posix` build | success, 81 targets, 0 warnings |
| `ctest -L unit` (`posix`) | 36/36 passed, 0 failed, ~59 s |
| `osal_tests` size | 170 952 B (unchanged) |

---

# Post-M3 state (TASK-017 / TASK-018)

Stage M3 moved every component into its layer directory and applied the `hq_`
prefix:

| Layer | Component directories |
| ----- | --------------------- |
| core | `src/core/hq_osal`, `src/core/hq_storage`, `src/core/hq_app_services` |
| hal | `src/hal/hq_hal` |
| io | `src/io/hq_input` |
| connectivity | `src/connectivity/hq_wifi`, `src/connectivity/hq_mongoose`, `src/connectivity/hq_net`, `src/connectivity/hq_mqtt`, `src/connectivity/hq_ota_http`, `src/connectivity/hq_wifi_provisioning` |
| integrations | `src/integrations/hq_integration`, `src/integrations/hq_thingsboard` |
| tools | `src/tools/hq_cmd` |

The move changed no logic. It updated the root `CMakeLists.txt`, the component
registry `cmake/hq_components.cmake`, the root `Kconfig` `source` statements,
the tests, the examples and the `REQUIRES`/`target_link_libraries` names. The
unit-test set, the dependency graph and the profiles are unchanged.

## Environment

| Item | Value |
| --- | --- |
| Git commit | `e559c0e` (branch `migration`, TASK-018, the tree this section describes) |
| Host | `Linux 7.2.10-200.fc44.x86_64` |
| Compiler | `cc (GCC) 16.2.1 20260819 (Red Hat 16.2.1-2)` |
| CMake / CTest | 4.3.0 / 4.3.0 |
| Python | 3.12.14 (`.venv`), `kconfiglib` 14.1.0, `pyyaml` 6.0.3 |

## Dependency graph (`tools/check_deps.py --strict`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
.venv/bin/python3 tools/check_deps.py --strict
```

Result: exit code `0`. Graph: **14** components, **23** dependency edges,
**0 violations**. Every component name is the prefixed one that the tree uses
(`hq_osal`, `hq_storage`, `hq_app_services`, `hq_hal`, `hq_input`, `hq_wifi`,
`hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_wifi_provisioning`,
`hq_integration`, `hq_thingsboard`, `hq_cmd`).

```text
hq_platform dependency check
root: /home/dima/projects/hq_workspace/hq_platform
components: hq_app_services, hq_cmd, hq_hal, hq_input, hq_integration, hq_mongoose, hq_mqtt, hq_net, hq_osal, hq_ota_http, hq_storage, hq_thingsboard, hq_wifi, hq_wifi_provisioning
dependency edges: 23

Cycles (0):
  none

Undeclared includes (0):
  none

Layer violations (0):
  none

Warnings (0):
  none

Strict mode: no violations.
```

## Profile set

The profile files are unchanged by M3. Their component closures are:

| Profile | Components enabled (besides the core) |
| --- | --- |
| `posix` | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_wifi_provisioning`, `hq_thingsboard`, `hq_cmd` |
| `posix_minimal` | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_thingsboard`, `hq_cmd` |
| `posix_provisioning` | same as `posix` |
| `posix_no_net` | none |
| `posix_core_only` | `hq_cmd` |
| `esp` | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_thingsboard`, `hq_cmd` |
| `esp_provisioning` | same as `posix` |
| `esp_core_only` | `hq_cmd` |

The core components of every profile are `hq_osal`, `hq_storage`,
`hq_app_services`, `hq_hal` and `hq_input`; the header-only integration
contract `hq_integration` is enabled in every profile as well. Full
descriptions are in `docs/ARCHITECTURE.md`.

## Builds and tests

```bash
cd /home/dima/projects/hq_workspace/hq_platform
cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build
ctest --test-dir build -L unit --output-on-failure
```

Result: configure `0`, build `0`, **36 / 36** unit tests passed, 0 failed,
total wall time **59.62 s**. The label mix is the same as in the post-M2
section (`app_services` 4, `hal` 7, `hq_net` 1, `hq_ota_http` 1, `mongoose` 4,
`mqtt` 2, `osal` 1, `platform` 4, `thingsboard` 2, `wifi` 2,
`wifi_provisioning` 12 tests).

The `osal_tests` binary remains **170 952 B** (`text` 132 160, `data` 1 456,
`bss` 36 256), matching the M0/M2 size; the move changed no OSAL code.

## Summary (post-M3)

| Check | Result |
| --- | --- |
| `check_deps.py --strict` | exit `0`, 0 violations (14 components, 23 edges) |
| `scripts/check_profiles.sh` (with `IDF_PATH`) | 19 passed, 0 failed, 0 skipped |
| `posix` build | success, 0 errors |
| `ctest -L unit` (`posix`) | 36/36 passed, 0 failed, ~59.6 s |
| `osal_tests` size | 170 952 B (unchanged) |
| Component names | all `hq_`-prefixed; no prefix-less component left |
| Layer layout | `core`, `hal`, `io`, `connectivity`, `integrations`, `tools` |

---

# Final state (M6 / TASK-026)

The final state of the migration: the layer layout of M3, the domain and
integration components of M4/M5, the example projects and their profiles, and
the CI quality gate of M6. Everything below was produced on the tree of
TASK-025 (`1b7e060`), which is the code state TASK-026 documents.

Compared with the post-M3 section, M4/M5 added `hq_safety`, `hq_puzzle`,
`hq_homeassistant` and the three example projects with their profiles
(`posix_core_only`, `esp_core_only`, `smart_home_wifi`, `smart_home_ha`,
`smart_home_ha_esp`). The test set grew from 36 to 42 tests in the full
`posix` profile and from 12 to 17 tests in the core-only profile.

## Environment

| Item | Value |
| --- | --- |
| Git commit | `1b7e060` (branch `migration`, TASK-025; TASK-026 documents this tree) |
| Host | `Linux 7.2.10-200.fc44.x86_64` |
| Compiler | `cc (GCC) 16.2.1 20260819 (Red Hat 16.2.1-2)` |
| CMake / CTest | 4.3.0 / 4.3.0 |
| Python | 3.12.14 (`.venv`), `kconfiglib` 14.1.0, `pyyaml` 6.0.3 |
| ESP-IDF | v5.5.4 (`/home/dima/projects/esp-idf`), target `esp32` |

## Dependency graph (`tools/check_deps.py --strict`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
.venv/bin/python3 tools/check_deps.py --strict
```

Result: exit code `0`. Graph: **17** components, **26** dependency edges,
**0 violations**.

```text
hq_platform dependency check
root: /home/dima/projects/hq_workspace/hq_platform
components: hq_app_services, hq_cmd, hq_hal, hq_homeassistant, hq_input, hq_integration, hq_mongoose, hq_mqtt, hq_net, hq_osal, hq_ota_http, hq_puzzle, hq_safety, hq_storage, hq_thingsboard, hq_wifi, hq_wifi_provisioning
dependency edges: 26

Cycles (0):
  none

Undeclared includes (0):
  none

Layer violations (0):
  none

Warnings (0):
  none

Strict mode: no violations.
```

The three components added after M3 (`hq_safety`, `hq_puzzle`,
`hq_homeassistant`) enter the graph inside their layer: the domain components
depend only on core, and `hq_homeassistant` depends only on the MQTT client
and the integration contract. No edge points upwards.

## Configuration gate (`scripts/check_profiles.sh`)

```bash
cd /home/dima/projects/hq_workspace/hq_platform
bash scripts/check_profiles.sh                    # POSIX profiles + negative tests
IDF_PATH=/home/dima/projects/esp-idf bash scripts/check_profiles.sh   # + ESP profiles
```

Result: **18 passed, 0 failed, 6 skipped** without `IDF_PATH` (the five ESP
profiles and the ESP build of `examples/core_cli` are skipped, never reported
as passed); with `IDF_PATH` exported the same run reports **24 passed,
0 failed, 0 skipped**.

```text
hq_platform configuration gate
  project:    /home/dima/projects/hq_workspace/hq_platform
  build root: /home/dima/projects/hq_workspace/hq_platform/build_profiles
  python:     /home/dima/.espressif/python_env/idf5.5_py3.12_env/bin/python3
  esp-idf:    /home/dima/projects/esp-idf
Dependency graph (tools/check_deps.py --strict):
  [ OK ] no cycles, no undeclared includes, no layer violations
Profiles (defconfig):
  [ OK ] esp profile esp_core_only.defconfig
  [ OK ] esp profile esp.defconfig
  [ OK ] esp profile esp_provisioning.defconfig
  [ OK ] posix profile posix_core_only.defconfig
  [ OK ] core tests posix_core_only.defconfig
  [ OK ] posix profile posix.defconfig
  [ OK ] posix profile posix_minimal.defconfig
  [ OK ] posix profile posix_no_net.defconfig
  [ OK ] posix profile posix_provisioning.defconfig
  [ OK ] posix profile smart_home_ha.defconfig
  [ OK ] esp profile smart_home_ha_esp.defconfig
  [ OK ] esp profile smart_home_wifi.defconfig
Example examples/core_cli:
  [ OK ] core_cli POSIX binary (posix_core_only)
  [ OK ] core_cli ESP project (esp_core_only)
Negative configuration tests (tests/config_negative):
  [ OK ] negative test eth_backend_without_wifi rejected with the expected message
  [ OK ] negative test gate_sync_without_integration rejected with the expected message
  [ OK ] negative test gate_tls_without_mqtt rejected with the expected message
  [ OK ] negative test integration_without_mqtt rejected with the expected message
  [ OK ] negative test mqtt_without_net rejected with the expected message
  [ OK ] negative test network_without_wifi rejected with the expected message
  [ OK ] negative test provisioning_without_net_wifi rejected with the expected message
  [ OK ] negative test two_integrations rejected with the expected message
  [ OK ] negative test two_integrations_non_thingsboard rejected with the expected message

24 passed, 0 failed, 0 skipped
```

Per-profile builds (POSIX, `-DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON`,
same flags as the gate). The count is the number of CMake `Built target`
lines; POSIX builds emit no compiler warnings.

| Profile | Targets built | Compiler warnings |
| --- | --- | --- |
| `posix` | 89 | 0 |
| `posix_minimal` | 70 | 0 |
| `posix_provisioning` | 89 | 0 |
| `posix_no_net` | 26 | 0 |
| `posix_core_only` | 29 | 0 |
| `smart_home_ha` | 75 | 0 |

## Image size report (`core_only` vs `smart_home_wifi`)

The two reference ESP images are built by the full profile gate. The report is
printed by `scripts/image_size_report.sh` from the gate's build directories:

```bash
cd /home/dima/projects/hq_workspace/hq_platform
bash scripts/image_size_report.sh
```

```text
hq_platform image size report
  build root: /home/dima/projects/hq_workspace/hq_platform/build_profiles
  baseline:   esp_core_only
  feature:    smart_home_wifi

Profile                Image file                 Size (bytes)     Size (KiB)
---------------------- ------------------------ -------------- --------------
esp_core_only          build_profiles/esp_core_only/hq_platform.bin         229984          224.6
smart_home_wifi        build_profiles/smart_home_wifi/hq_platform.bin         995968          972.6

Delta (smart_home_wifi - esp_core_only): 765984 B (748.0 KiB, 4.33x)
```

| Profile | `hq_platform.bin` | Contents |
| --- | --- | --- |
| `esp_core_only` | **229 984 B** (224.6 KiB) | core + domain + CLI, no connectivity |
| `smart_home_wifi` | **995 968 B** (972.6 KiB) | core + domain + Wi-Fi/MQTT/provisioning + ThingsBoard + CLI |
| Delta | **765 984 B** (748.0 KiB, 4.33x) | the connectivity, provisioning and integration stack |

The other ESP profiles of the gate: `esp` and `esp_provisioning` are
995 968 B each, `smart_home_ha_esp` is 982 400 B (959.4 KiB). The core-only
image is the smallest complete platform image; the smart-home image is the
reference product image.

## Unit tests

### Full `posix` profile

```bash
cd /home/dima/projects/hq_workspace/hq_platform
ctest --test-dir build_profiles/posix -L unit --output-on-failure
```

Result: **42 / 42 tests passed, 0 failed**, total wall time **59.98 s**.

```text
app_services         =   0.00 sec*proc (4 tests)
core_cli             =   0.01 sec*proc (1 test)
domain               =   0.00 sec*proc (2 tests)
hal                  =   0.01 sec*proc (7 tests)
homeassistant        =   0.00 sec*proc (1 test)
hq_net               =   0.00 sec*proc (1 test)
hq_ota_http          =   0.11 sec*proc (1 test)
integrations         =   0.00 sec*proc (1 test)
mongoose             =   3.26 sec*proc (4 tests)
mqtt                 =   4.49 sec*proc (2 tests)
osal                 =   2.31 sec*proc (1 test)
platform             =   0.00 sec*proc (4 tests)
puzzle               =   0.00 sec*proc (1 test)
safety               =   0.00 sec*proc (1 test)
smart_home_button    =   0.02 sec*proc (1 test)
thingsboard          =   1.55 sec*proc (2 tests)
tools                =   1.14 sec*proc (1 test)
unit                 =  59.97 sec*proc (42 tests)
wifi                 =  33.02 sec*proc (2 tests)
wifi_provisioning    =  14.06 sec*proc (12 tests)
```

The `smart_home_button` entry is the example broker test registered by
`examples/smart_home_button/CMakeLists.txt`; the `homeassistant` entry is the
pure-logic discovery-document test, which is registered in every profile so
the second integration's wire format stays verified. The `posix` profile also
builds `examples/smart_home_button`. `examples/smart_home_ha` is built by the
`smart_home_ha` profile instead; that profile registers its
`smart_home_ha_smoke_test` under the same `unit` label.

### Core-only profile

```bash
cd /home/dima/projects/hq_workspace/hq_platform
ctest --test-dir build_profiles/posix_core_only -L unit --output-on-failure
```

Result: **17 / 17 tests passed, 0 failed**, total wall time **3.53 s**.

```text
app_services     =   0.00 sec*proc (4 tests)
core_cli         =   0.01 sec*proc (1 test)
domain           =   0.00 sec*proc (2 tests)
hal              =   0.01 sec*proc (7 tests)
homeassistant    =   0.00 sec*proc (1 test)
integrations     =   0.00 sec*proc (1 test)
osal             =   2.36 sec*proc (1 test)
platform         =   0.00 sec*proc (4 tests)
puzzle           =   0.00 sec*proc (1 test)
safety           =   0.00 sec*proc (1 test)
tools            =   1.15 sec*proc (1 test)
unit             =   3.53 sec*proc (17 tests)
```

The profile enables no connectivity component, so this is its complete test
set: the platform core, the two domain components, the `core_cli` smoke test,
the pure-logic Home Assistant discovery test and the `hq_cmd` self-test.

### Python tool tests

```bash
cd /home/dima/projects/hq_workspace/hq_platform
.venv/bin/python3 -m pytest tests/tools -q
```

Result: **130 passed** (dependency checker, profile/Kconfig tooling and the
contract code generators).

## `osal_tests` binary size

```bash
cd /home/dima/projects/hq_workspace/hq_platform
stat -c%s build_profiles/posix/tests/osal_tests
size build_profiles/posix/tests/osal_tests
```

| Metric | Value |
| --- | --- |
| File size | **171 000 B** (167.0 KiB) |
| `text` | 132 344 B |
| `data` | 1 456 B |
| `bss` | 36 256 B |
| `dec` | 170 056 B |

The OSAL test binary is identical in size in every POSIX profile
(`posix`, `posix_minimal`, `posix_provisioning`, `posix_no_net`,
`posix_core_only`, `smart_home_ha`), which confirms that the OSAL test target
does not depend on the network stack.

## Summary (final M6)

| Check | Result |
| --- | --- |
| `check_deps.py --strict` | exit `0`, 0 violations (17 components, 26 edges) |
| `scripts/check_profiles.sh` | 18 passed, 0 failed, 6 skipped (no `IDF_PATH`); 24 passed, 0 failed, 0 skipped with `IDF_PATH` |
| `posix` build | success, 89 targets, 0 warnings |
| `posix_minimal` build | success, 70 targets, 0 warnings |
| `posix_provisioning` build | success, 89 targets, 0 warnings |
| `posix_no_net` build | success, 26 targets, 0 warnings |
| `posix_core_only` build | success, 29 targets, 0 warnings |
| `smart_home_ha` build | success, 75 targets, 0 warnings |
| `ctest -L unit` (`posix`) | 42/42 passed, 0 failed, ~60 s |
| `ctest -L unit` (`posix_core_only`) | 17/17 passed, 0 failed, ~3.5 s |
| `pytest tests/tools` | 130 passed |
| `esp_core_only` image | `hq_platform.bin` 229 984 B |
| `smart_home_wifi` image | `hq_platform.bin` 995 968 B (delta 765 984 B, 4.33x) |
| `osal_tests` size | 171 000 B |
| Layer layout | `core`, `hal`, `io`, `domain`, `connectivity`, `integrations`, `tools` (fieldbus deferred) |

# Home Assistant enablement (TASK-027–TASK-035)

The Home Assistant product-enablement plan (`docs/archive/0002-ha-product-enablement.md`)
landed on top of the M6 tree and closed the three gaps that blocked the
`hq_led_lamp` migration: the verified-mTLS transport composition (G1), the
broker last will (G2) and the dimmable light entity (G3). This section records
the checks the closeout (TASK-035) ran, so the numbers above stay the M6
baseline and this section is the HA baseline the product pins.

## Environment

| Item | Value |
| --- | --- |
| Git commit | the TASK-035 commit (see `docs/archive/0002-ha-product-enablement.md`, "Closeout (TASK-035)") |
| Host | `Linux 7.2.10-200.fc44.x86_64` |
| Compiler | `cc (GCC) 16.2.1 20260819 (Red Hat 16.2.1-2)` |
| CMake / CTest | 4.3.0 / 4.3.0 |
| Python | 3.12.14 (`.venv`), `kconfiglib` 14.1.0, `pyyaml` 6.0.3 |
| ESP-IDF | v5.5.5 (`/home/dima/projects/esp-idf`), target `esp32` |
| Docker | available; `eclipse-mosquitto:2` for the broker suites |

## Dependency graph (`tools/check_deps.py --strict`)

Unchanged by the plan: `tools/layers.yml` gained no component and no edge,
because the new code lives in the existing `hq_mqtt` and `hq_homeassistant`
components and in the header-only `hq_integration`.

| Item | Value |
| --- | --- |
| Components | 17 |
| Dependency edges | 26 |
| Cycles / undeclared includes / layer violations | 0 / 0 / 0 |
| Result | `Strict mode: no violations.` (exit `0`) |

## Configuration gate (`scripts/check_profiles.sh`)

The plan added two negative configurations (`homeassistant_without_mqtt`,
`mqtt_message_bound_too_small`), so the gate has two more cases than the M6
baseline:

| Mode | Result |
| --- | --- |
| without `IDF_PATH` | **20 passed, 0 failed, 6 skipped** (the five ESP profiles and the ESP `core_cli` project skipped, never passed) |
| with `IDF_PATH` (ESP-IDF v5.5.5) | **26 passed, 0 failed, 0 skipped** |

## Unit tests

| Profile | Result |
| --- | --- |
| `posix` (`ctest -L unit`) | 42/42 passed, 0 failed |
| `smart_home_ha` (`ctest -L unit`) | 41/41 passed, 0 failed |
| `hq_homeassistant_discovery_tests` | 23 cases |
| `hq_homeassistant_tests` | 42 cases |
| `hq_homeassistant_verified_transport_tests` | 8 cases |
| `pytest tests/tools -q` | 132 passed |

## Broker integration harness (`scripts/validate_broker_integration_tests.sh`)

**54 passed, 0 failed, 0 not-run.** The plan added three binaries to the four of
the M6 baseline:

| Binary | Cases | Infrastructure |
| --- | --- | --- |
| `mqtt_functional_tests` | 1 | TLS broker `127.0.0.1:8883` |
| `mqtt_will_broker_tests` | 2 | plaintext Mosquitto `127.0.0.1:1887` |
| `hq_homeassistant_will_broker_tests` | 2 | plaintext Mosquitto `127.0.0.1:1888` |
| `hq_homeassistant_broker_tests` | 3 | plaintext Mosquitto `127.0.0.1:1889` |
| `hq_homeassistant_mtls_broker_tests` | 5 | mutual-TLS Mosquitto `127.0.0.1:8890` + hostname mismatch `:8891` |
| `tb_reconnect_integration_tests` | 2 | Mosquitto `127.0.0.1:1884` with stop/start |
| `tb_tls_integration_tests` | 3 | TLS endpoints `localhost:8885` / `:8886` |

## ESP builds

| Target | Result |
| --- | --- |
| `examples/esp/wifi_provisioning_demo` (`idf.py fullclean && idf.py build`) | exit `0`; only the pre-existing `captive_dns_server.c:34: 'be16' defined but not used` warning |
| five ESP profiles + the ESP `core_cli` project (in `check_profiles.sh`) | pass (part of the `26 passed` run above) |

## Summary (HA enablement closeout)

| Check | Result |
| --- | --- |
| `tools/check_deps.py --strict` | exit `0`, 0 violations (26 edges) |
| `scripts/check_profiles.sh` (no `IDF_PATH`) | 20 passed, 0 failed, 6 skipped |
| `scripts/check_profiles.sh` (ESP-IDF v5.5.5) | 26 passed, 0 failed, 0 skipped |
| `posix` build + `ctest -L unit` | success, 42/42 |
| `smart_home_ha` build + `ctest -L unit` | success, 41/41 |
| `validate_broker_integration_tests.sh` | 54 passed, 0 failed, 0 not-run |
| `pytest tests/tools` | 132 passed |
| ESP `wifi_provisioning_demo` build | exit `0`, no new warning |
| HIL / on-device | **not run** (no board attached; product HIL stages own it) |
| OTA under the HA profile (P4) | **deferred by decision** (owner product D3) |
