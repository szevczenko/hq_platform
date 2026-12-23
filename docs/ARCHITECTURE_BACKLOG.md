# HQ Platform — Architecture Backlog

Outcome of the architecture review of 2026-12-15. Each entry below is a work
package for an **architect agent**. The architect does not implement: it reads
the listed files, resolves the open points, and writes a step-by-step plan that
an **implementer agent** (a smaller model) can execute without making design
decisions.

## 1. Why this backlog exists

The platform has to serve four product families:

1. Escape-room gateway and puzzle modules, communicating over CAN.
2. Controllers for agricultural machines.
3. Connections to IoT platforms (Home Assistant, ThingsBoard, others).
4. Smart-home devices.

The architecture review of 2026-12-15 produced a list of work packages. The
packages that are finished have been removed from this file (their history is in
`git log`, commit messages carry the `ARCH-nn` id). What is left is the work
that is still open: the Phase 3 packages that have not started, and the
**Future release** section with the remainder of packages that are done except
for the items listed there.

## 2. Rules for the architect

### 2.1 What to keep intact

- The layer matrix in `tools/layers.yml` and `docs/ARCHITECTURE.md` §2.
  Dependencies point downwards only.
- The single component registry in `cmake/hq_components.cmake`. A disabled
  component must be absent from both the POSIX and the ESP-IDF build.
- Every component builds on POSIX. New hardware-facing code gets a POSIX
  backend or a mock so its tests run on the host.
- Domain components (`src/domain/*`) have no dependency on OSAL, HAL, or
  transport. Clock, storage and I/O are injected.
- Component names carry the `hq_` prefix (ESP-IDF derives the component name
  from the directory basename).

### 2.2 Adding or removing a component

Touch these in this order, and keep them consistent:

1. `tools/layers.yml` (component → layer)
2. Kconfig: the component's own `Kconfig`, sourced from the root `Kconfig`
3. `cmake/hq_components.cmake` (registry entry)
4. The component `CMakeLists.txt` (both the `ESP_PLATFORM` and the host branch)
5. `docs/ARCHITECTURE.md` (layer tree, profile table)
6. `tests/tools/test_kconfig_symbols.py` and `tests/config_negative/` when a
   Kconfig symbol or a forbidden combination changes

### 2.3 Verification gate

Every implementer step must end with the checks that apply to it. All of these
run on the host without hardware:

| Check | Command |
| --- | --- |
| Dependency graph | `python3 tools/check_deps.py --strict` |
| All profiles + negative configs | `bash scripts/check_profiles.sh` |
| Tooling tests | `python3 -m pytest tests/tools -q` |
| Contracts | `python3 tools/codegen/validate.py` |
| Unit tests | configure with `-DHQ_DEFCONFIG=defconfig/posix.defconfig -DHQ_BUILD_TESTS=ON`, build, then `ctest --output-on-failure` |

ESP-IDF profiles are built by `check_profiles.sh` only when `IDF_PATH` is set;
without it they are reported as skipped. Broker-backed tests
(`scripts/validate_broker_integration_tests.sh`) need local containers. A plan
must say which of these the implementer is expected to run and must not claim
ESP or broker coverage that was skipped.

### 2.4 What the architect's plan must contain

For each work package, produce:

- **Decisions taken**: every open point from the package, resolved, with one
  line of reasoning. If a point is marked "human decision", stop and ask.
- **Ordered implementer steps**. Each step:
  - changes one thing and leaves the tree building and the gate green;
  - names the exact files to create, edit or delete;
  - gives the function signatures, Kconfig symbols and struct fields to add,
    written out in full, so the implementer does not design an API;
  - names the tests to add or update and the commands to run;
  - fits in one commit.
- **Out of scope**: what the implementer must not touch.

Do not use `TASK-nnn` identifiers in code or comments; that scheme belongs to
the finished migration. Refer to packages by their `ARCH-nn` id in commit
messages only.

### 2.5 Human decisions

| Id | Question | Blocks | Status |
| --- | --- | --- | --- |
| H2 | Are the keys that were in `cert/` test-only material? | F-05 | Assumed yes (they are no longer in the index). Rewriting history stays a human decision |
| H4 | CANopen stack | F-13 | **Decided (2026-12-18):** adopt CANopenNode (Apache-2.0, in use) |
| H5 | Is STM32 (or another non-ESP MCU) a real target? | ARCH-31 priority | **Decided (2026-12-18):** yes, other MCUs will come, but no date. ARCH-31 is on hold by the owner, see its entry |
| H7 | Does a product need Ethernet soon? | F-03 | **Decided:** a board with Ethernet exists, a backend is planned; `HQ_NET_ETH` stays as a skeleton. Node-RED slot kept for the escape room |

## 3. Order of work

```text
Phase 3          core flexibility    ARCH-30, ARCH-31 (on hold), ARCH-34
Future release   remainder of done packages: F-03, F-05, F-12, F-13, F-14, F-22, F-32
```

The `F-nn` entries keep the number of the package they come from (F-13 is the
rest of ARCH-13). Code, tests and documentation may still cite the original
`ARCH-nn` ids; look them up in `git log`.

---

## Phase 3 — Core flexibility

### ARCH-30 Generic lifecycle gates

**Problem.** `src/core/hq_app_services/hq_app_state.c` (1193 lines, header
721 lines) hard-codes the states NETWORK, PROVISIONING, TLS and SYNC and
their events. The gates are Kconfig symbols in the root `Kconfig`
(`HQ_APP_GATE_*`) compiled in with `#if`. A core component thus encodes the
start-up sequence of a Wi-Fi/MQTT device. A CAN node has a different
sequence (bus up, NMT operational or J1939 address claimed), and each new
product family would add more states and more `#if`.

**Goal.** The state machine keeps its fixed frame — BOOT, FILESYSTEM,
CONFIGURATION, ONLINE, SAFE_OFF, FATAL, OTA, the retry/backoff logic, the
session-stamped event delivery — and the stages between CONFIGURATION and
ONLINE become an ordered list of gates that the profile registers at init.

**Read first.** `hq_app_state.h` in full (the transition-owner and stale-event
rules are the valuable part and must survive),
`tests/app_services/app_services_test.c`, `app_state_gates_test.c`, the
"Application lifecycle" menu of the root `Kconfig`, the three callers:
`examples/smart_home_ha/smart_home_ha.c`,
`examples/smart_home_button/smart_home_button.c`,
`examples/common/iot_device_template.c`.

**Open points for the architect.**
- Gate descriptor: name, pass event, fail event, retry class, and whether a
  later loss of the gate drops the device back to that gate or to SAFE_OFF.
- Provisioning is a sub-state of the network gate today; decide how nesting is
  expressed or whether it becomes an ordinary gate.
- Whether the `HQ_APP_GATE_*` Kconfig symbols remain as profile switches that
  select which gates the reference applications register (recommended), or
  disappear.
- Fixed maximum number of gates; no allocation.

**Constraints.** Behaviour of the existing profiles is unchanged; the
existing tests are ported, not deleted. This is an API break for products;
include a migration note.

**Best after** ARCH-12, which shows what a CAN node needs from the lifecycle.

### ARCH-31 Split the OSAL into FreeRTOS and ESP-IDF parts

> **Status: ON HOLD (owner decision, 2026-12-18). Do not implement or plan
> this package.** The owner wants to think about the OSAL/HAL split first.
> H5 is answered in principle (other MCUs will come) but the design is open.
> Skip it when picking the next task; lift this note only on the owner's word.

**Problem.** `src/core/hq_osal/esp/` mixes two things: primitives that only
need FreeRTOS (task, queue, mutex, semaphores, timer) and services that need
ESP-IDF (OTA, partitions, littlefs glue, VFS-based file/dir/mount, logging).
Any other FreeRTOS target would have to copy the directory.

**Goal.** `src/core/hq_osal/freertos/` holds the FreeRTOS-only
implementations with vendor-neutral includes; `src/core/hq_osal/esp/` keeps
the ESP-IDF services. The ESP build compiles both. No behaviour change.

**Read first.** `src/core/hq_osal/CMakeLists.txt`, every file in
`src/core/hq_osal/esp/`, `src/core/hq_osal/include/`, `tests/osal/`,
`tests/platform/`.

**Open points for the architect.**
- ESP-IDF includes FreeRTOS headers as `freertos/FreeRTOS.h`; other ports use
  `FreeRTOS.h`. Choose one mechanism (a small private include shim is
  recommended).
- Other components reach into `src/core/hq_osal/esp` and `posix` by relative
  path for `osal_impl_*.h` (see the `CMakeLists.txt` of `hq_mongoose`,
  `hq_mqtt`, `hq_thingsboard`, `hq_homeassistant`, `hq_cmd`). The split is the
  moment to export those through the `hq_osal` target instead of hand-written
  paths.
- Review ISR-safe variants: which primitives offer a from-ISR call today and
  which the CAN receive path of ARCH-10 needs.

**Scope limit.** Do not add an STM32 port here. Priority depends on H5.

### ARCH-34 Simplify Wi-Fi management and provisioning

**Problem.** `hq_wifi` and `hq_wifi_provisioning` are about 11 000 lines, the
largest body of first-party code, and the least shared across the four
product families. The root `ToDo` file lists the known issues: an
over-complicated admission mechanism in the ESP `wifi_hal_driver`, many
semaphores and boolean flags in `wifi_managment.c` that stand in for a state
enum, repeated unlock-before-return paths, two mutexes per module
(`s_mutex`, `s_lifecycle_mutex`), duplicated helpers, a timer that needs two
flags to be deleted safely, and an open question whether
`wifi_provisioning.c` is needed at all.

**Goal.** Same external behaviour, less state. The architect turns each
`ToDo` item into either a concrete refactoring step or a documented "leave as
is, because…".

**Read first.** `ToDo`, `src/connectivity/hq_wifi/wifi_managment.c` and `.h`,
both `platforms/*/wifi_hal_driver.c`,
`src/connectivity/hq_wifi_provisioning/*.c`, `tests/wifi/`,
`tests/wifi_provisioning/` (including the race tests and
`scripts/validate_wifi_provisioning_races.sh`), `docs/WIFI_LOGGING_POLICY.md`.

**Constraints.**
- Behaviour-preserving: the existing tests are the safety net and are not
  weakened. One concern per implementer step.
- The timer item ("delete should stop, then report deletion") is an OSAL
  change; plan it as its own step with OSAL tests on both backends.
- No new features (IPv6 and power save from the `ToDo` are out of scope).
- Hardware-in-the-loop checklists in `docs/tests/` cannot be run by an agent;
  the plan lists them as a human follow-up.

---

## Future release

Packages that are implemented and in the tree. Only the items below are
missing. Nothing here blocks the current profiles.

### F-03 Ethernet backend and Node-RED bridge (rest of ARCH-03)

`HQ_NET_ETH` is a skeleton: it implements the `hq_net` interface and reports
that the link cannot be brought up. `HQ_INTEGRATION_NODERED` is a reserved
choice entry with no component behind it. Both stay by decision H7, so the
rule "no Kconfig symbol without code" is not met for these two.

**To do.** The `esp_eth` backend once the Ethernet board is part of a product;
a Node-RED integration component for the escape-room game controller. Each
brings its own negative configs and tests.

### F-05 Test keys in the git history (rest of ARCH-05)

`cert/*.key|crt|pem` are generated and ignored, but the old keys are still in
the history and must be treated as public.

**To do (human).** Decide whether to rewrite history. Until then nothing but
tests may trust that CA.

### F-12 ESP build of the escape-room apps (rest of ARCH-12)

Gateway and puzzle node build and run on POSIX only (virtual bus and
SocketCAN). `examples/esp/can_demo` shows `hq_can` on the ESP, but the two
reference applications have no ESP project.

**To do.** ESP-IDF projects for the node and the gateway, built by
`check_profiles.sh` when `IDF_PATH` is set, and a bench run of both.

### F-13 CANopen follow-ups (rest of ARCH-13)

- Generate the object dictionary from `contracts/devices/*.yaml` (ARCH-21
  produced the entity table, not the OD).
- Node-id assignment for production (LSS or DIP switches); today ids are fixed
  at build time.
- Object storage (`CO_CONFIG_STORAGE` is off).
- A full NMT master in the gateway (node guarding, SDO configuration of
  nodes); NMT reset-node and reset-communication are acknowledged but not
  acted on.
- Wire SDO object `0x2000` (liveness timeout) to `hq_liveness`.
- One RPDO has a single receive slot: two commands closer together than a
  node step coalesce (the last wins).
- SDO writes to communication objects persist in the process-global OD across
  `er_node_init`.
- More than one CANopen node per process (the OD is global).
- Run on the bench against real hardware.

### F-14 J1939 follow-ups (rest of ARCH-14)

The core (address claim, BAM and RTS/CTS transport) is done. Open: the list of
PGNs of the first product (needs a product and its specification, do not
invent a catalogue), DM1 diagnostics, retransmission after a lost data packet
(the receiver aborts today), more than one outgoing transfer at a time, and
ISOBUS as a separate package. A plan must state that the platform provides
communication and I/O building blocks and is not a functional-safety element.

### F-22 ThingsBoard gateway API and child availability (rest of ARCH-22)

Child devices work for Home Assistant. Open:

- ThingsBoard gateway MQTT API (connect/disconnect child, telemetry and RPC per
  child); `tb_integration.c` returns `HQ_INTEGRATION_ERR_UNSUPPORTED` today.
- Two-topic availability, so children go unavailable in Home Assistant when
  the gateway itself dies.
- `mqtt_app_post_data` cannot retain; a removed child's discovery is cleared
  with an empty payload that the broker does not keep.
- Limit to document or lift: one command subscription per device, so gateway
  plus children must fit `MAX_SUBSCRIPTIONS` (10).

### F-32 ESP-IDF hook for product extension (rest of ARCH-32)

The product Kconfig and component entry point (`HQ_PRODUCT_DIR`) works for the
host/POSIX build. ESP products still follow the `external_consumer_demo`
pattern.

**To do.** An equivalent hook in the ESP-IDF root project.

---

## 4. Explicitly not planned

- New HAL peripherals (UART, ADC, I2C, SPI) without a product that needs
  them. Add each with its first consumer.
- Running two integrations in one image.
- An STM32 or NXP port before H5 is answered.
- ISOBUS, before J1939 (F-14) is in use.
