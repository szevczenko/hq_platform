# Migration baseline (M0 / TASK-004) and post-M2/M3 state

Reference results of the POSIX profiles, the unit-test suite, the size of the
`osal_tests` binary and the `tools/check_deps.py` report, recorded **before**
the structural changes of the migration (M0 exit criterion: *"baseline
zielony"*, see `docs/MIGRATION_PLAN.md`, section 4). The last section records
the same checks after the M3 move/rename stage (TASK-017, TASK-018), which is
the layout documented in `docs/ARCHITECTURE.md`.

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
