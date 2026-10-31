# Migration baseline (M0 / TASK-004)

Reference results of the POSIX profiles, the unit-test suite, the size of the
`osal_tests` binary and the `tools/check_deps.py` report, recorded **before**
the structural changes of the migration (M0 exit criterion: *"baseline
zielony"*, see `docs/MIGRATION_PLAN.md`, section 4).

Every number below was produced on this tree with the commands listed next to
it; re-running them reproduces the stated results.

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
warnings. (`posix_minimal` disables `CONFIG_WIFI_HTTP_PROVISIONING`, so the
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

## Summary

| Check | Result |
| --- | --- |
| `posix` build | success, 73 targets, 0 warnings |
| `posix_minimal` build | success, 55 targets, 0 warnings |
| `posix_provisioning` build | success, 73 targets, 0 warnings |
| `ctest -L unit` | 30/30 passed, 0 failed, ~59 s |
| `osal_tests` size | 170 952 B |
| `check_deps.py --report` | 5 violations (1 cycle, 0 undeclared includes, 4 layer violations, 0 warnings) |
