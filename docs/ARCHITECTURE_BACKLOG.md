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

Today the code covers families 3 and 4 only (Wi-Fi + MQTT + ThingsBoard/Home
Assistant). The layer structure is sound and stays. The backlog removes dead
weight, adds the missing CAN foundation, and loosens the abstractions that
assume "one Wi-Fi device, one broker, one lamp".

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

### 2.5 Human decisions needed before some packages start

| Id | Question | Blocks | Recommended default |
| --- | --- | --- | --- |
| H1 | **Done (deleted).** Delete the untracked `src/osal/` directory (a stray littlefs checkout with its own `.git`)? It is not referenced by any build file. | nothing | delete |
| H2 | Are the keys in `cert/` test-only material? | ARCH-05 | yes, generate them instead |
| H3 | Where does `c4_model/` live? 15 files cite it as the source of truth and it is not in this repository. | ARCH-04 | import the cited documents into `docs/`, or drop the references |
| H4 | CANopen stack: adopt an existing one (for example CANopenNode) or write a minimal subset? | ARCH-13 | **Decided (2026-12-18):** adopt CANopenNode. Licence check (Apache-2.0 expected) is still part of the plan |
| H5 | Is STM32 (or another non-ESP MCU) a real target for CAN nodes or agricultural controllers? | ARCH-31 priority | **Decided (2026-12-18):** yes, other MCUs will come (that is what OSAL and HAL are for), but no date. ARCH-31 is on hold by the owner, see its entry |
| H6 | Rename `hq_safety`? It is a heartbeat watchdog and a manual-mode flag, not functional safety. | ARCH-33 | **Decided (2026-12-18):** rename to `hq_liveness` |
| H7 | Does a product need Ethernet soon (the escape-room gateway might)? | ARCH-03 | **Decided:** a board with Ethernet exists, a backend is planned; keep `HQ_NET_ETH` (skeleton). Node-RED slot kept for the escape room |

## 3. Order of work

```text
Phase 0  cleanup            ARCH-01 .. ARCH-05      independent of each other
Phase 1  CAN foundation     ARCH-10 → ARCH-11 → ARCH-12 → (ARCH-13, ARCH-14)
Phase 2  integrations       ARCH-20 → ARCH-21 → ARCH-22
Phase 3  core flexibility   ARCH-30, ARCH-31, ARCH-32, ARCH-33, ARCH-34
Later                       ARCH-06
```

Phase 1 and Phase 2 can run in parallel. ARCH-12 comes as early as possible:
a real CAN ↔ MQTT flow is the fastest way to find out which current
abstractions have to change. ARCH-22 and ARCH-30 should use what ARCH-12
teaches.

---

## Phase 0 — Cleanup

### ARCH-01 Build Mongoose from one source

> **Status: done.** `mongoose.c`/`mongoose.h` are no longer in `src/`;
> `hq_mongoose` compiles `third_party/mongoose/mongoose.c` and exposes its
> include path (`HQ_MONGOOSE_*` in `cmake/modules.cmake`). Gate green.

**Problem.** `src/connectivity/hq_mongoose/mongoose.c` and `mongoose.h` are
byte-identical copies of the files in the `third_party/mongoose` submodule
(version 7.23, about 38 000 lines). The component globs its own directory for
sources, while the pack utility already comes from `third_party/mongoose`.

**Goal.** The copy is deleted; `hq_mongoose` compiles `mongoose.c` from
`third_party/mongoose` and exposes its include path.

**Read first.** `src/connectivity/hq_mongoose/CMakeLists.txt`,
`cmake/modules.cmake` (how cJSON is exposed from `third_party`),
`cmake/packed_fs_generate.cmake`, `tools/check_deps.py` (how includes are
resolved to components).

**Constraints.**
- Components that include `mongoose.h` (`hq_mqtt` backend, `hq_ota_http`,
  `hq_wifi_provisioning`) must still resolve it through `hq_mongoose`; no
  component may add `third_party/mongoose` to its own include path.
- `posix/mongoose_config.h` and `esp/mongoose_config.h` stay in the component.
- `check_deps.py --strict` must stay clean; adjust how it treats the header if
  needed, and cover that in `tests/tools/test_check_deps.py`.

**Done when.** The two files are gone from `src/`, all profiles build, unit
tests pass, and the ESP image size in `docs/ARCHITECTURE.md` is unchanged or
the table is updated.

**Note.** The local checkout of `third_party/mongoose` contains untracked
files; the plan must not depend on them.

### ARCH-02 Make domain components opt-in

> **Status: done.** `HQ_PUZZLE` and `HQ_SAFETY` default to `n`; only `posix`
> and `posix_core_only` enable them, so the domain tests stay in the gate.
> `HQ_APP_GATE_HEARTBEAT` was left without a `depends on HQ_SAFETY` because
> `hq_app_state.c` does not use the component.

**Problem.** `HQ_PUZZLE` and `HQ_SAFETY` are `default y`, so the escape-room
puzzle API is linked into every image, including the smart-home lamp. No
example, integration or tool uses either component.

**Goal.** Both default to `n`. A profile that needs them enables them
explicitly.

**Read first.** `src/domain/hq_puzzle/Kconfig`, `src/domain/hq_safety/Kconfig`,
every file in `defconfig/`, `scripts/check_profiles.sh`, `tests/CMakeLists.txt`
(domain tests carry the labels `unit;domain;...`),
`tests/tools/test_core_only_profiles.py`, `docs/ARCHITECTURE.md` §3.

**Open points for the architect.**
- `check_profiles.sh` runs the domain unit tests in the `*_core_only`
  profiles. Decide which profile keeps the domain components enabled so the
  tests still run in the gate (recommended: `posix` and `posix_core_only` keep
  them, product profiles such as `smart_home_*` drop them).
- `HQ_APP_GATE_HEARTBEAT` describes "the local safety logic". Check whether it
  needs a `depends on HQ_SAFETY`; `hq_app_state.c` does not include the
  component today.

**Done when.** `smart_home_*` profiles build without `hq_puzzle` and
`hq_safety`; the domain tests still run in the gate; the profile table and
the "defaults to y" paragraph in `docs/ARCHITECTURE.md` are corrected.

### ARCH-03 Remove options that have no implementation

> **Status: partly done.** STM32/NXP removed. `HQ_NET_ETH` and
> `HQ_INTEGRATION_NODERED` deliberately kept (see H7); their help texts now say
> they are a skeleton / reserved slot. The "no symbol without code" criterion is
> therefore not met for these two.

**Problem.** The Kconfig tree advertises things that do not exist:

- `HQ_INTEGRATION_NODERED` — a choice entry with no component.
- `HQ_PLATFORM_STM32`, `HQ_PLATFORM_NXP` — `depends on BROKEN`.
- `HQ_NET_ETH` — backend file of 51 lines that is a placeholder.

**Goal.** Remove them, together with the documentation that describes them as
available. They return when a real implementation lands.

**Read first.** root `Kconfig`, `src/connectivity/hq_net/Kconfig`,
`src/connectivity/hq_net/CMakeLists.txt`, `src/connectivity/hq_net/hq_net.c`,
`src/connectivity/hq_net/backends/eth/`, `tests/config_negative/`
(`two_integrations_non_thingsboard`, `network_without_wifi`,
`eth_backend_without_wifi` reference these symbols),
`tests/tools/test_kconfig_symbols.py`, `docs/KCONFIG_GUIDE.md`, the Node-RED
column of the table in `src/integrations/hq_integration/include/hq_integration.h`.

**Constraints.**
- Keep the backend-selection structure of `hq_net` (ops table, private
  backend header); only the stub goes.
- Each removed negative test is either rewritten against a remaining symbol or
  deleted with a stated reason; the expected totals in `docs/ARCHITECTURE.md`
  ("26 passed") are updated.
- Depends on human decision H7 for the Ethernet part.

**Done when.** No Kconfig symbol exists without code behind it and the gate is
green.

### ARCH-04 Documentation and defaults cleanup

> **Status: done.** `c4_model` references removed (H3 resolved as "drop the
> references": the cited documents are not available, the explanations stay in
> the text); migration records moved to `docs/archive/`; `TASK-nnn` markers
> removed from code and docs outside the archive; `MQTT_DEFAULT_ADDRESS` is
> empty; `hq_led_lamp/docs/MIGRATION_PLAN.md` deleted by the owner's decision.

**Problem.**
- 15 files cite `c4_model/...` as the source of truth; the directory is not in
  the repository (H3).
- Migration records dominate `docs/`: `MIGRATION_BASELINE.md` (882 lines),
  `MIGRATION_PLAN.md`, `adr/0002-ha-product-enablement.md` (1149 lines).
- `hq_led_lamp/docs/MIGRATION_PLAN.md` is a product document stored in the
  platform repository.
- `TASK-nnn` markers remain in about 10 files outside `docs/` (tests,
  scripts, examples) and in `src/integrations/hq_homeassistant/README.md`.
- Kconfig defaults carry one developer's network:
  `MQTT_DEFAULT_ADDRESS="mqtt://192.168.1.169:1883"`.
- The root `ToDo` file overlaps with this backlog (its Wi-Fi items are
  ARCH-34).

**Goal.** A reader finds the current architecture without reading migration
history, every cited document exists, and defaults are neutral.

**Scope.** Move finished migration records to `docs/archive/`; fix or remove
`c4_model` references per H3; move the `hq_led_lamp` plan out (to its own
repository — the plan lists it as a file to hand over, the implementer does
not push to another repository); remove `TASK-nnn` markers from code comments
while keeping the explanation they were attached to; replace site-specific
defaults with neutral ones (for example an empty address that fails
validation with a clear message).

**Constraint.** Documentation only, plus Kconfig default strings. No
behaviour change other than the defaults; check which tests and examples rely
on the old default address.

### ARCH-05 Generate test certificates instead of committing keys

> **Status: done.** `cert/*.key|crt|pem` are gitignored and removed from the
> index (H2 assumed: test-only material). `scripts/generate_mqtt_test_certs.sh`
> is idempotent (`--force` regenerates); `validate_broker_integration_tests.sh`
> and the `cmd_demo` ESP example generate `cert/` when it is empty.
> **The old keys are still in the git history** and must be treated as public;
> rewriting history is left to a human. Nothing but tests may trust that CA.

**Problem.** `cert/` holds committed private keys (`ca.key`, `server.key`,
`client.key`). `scripts/generate_mqtt_test_certs.sh` already exists.

**Read first.** `scripts/generate_mqtt_test_certs.sh`,
`scripts/validate_broker_integration_tests.sh`,
`tests/hq_homeassistant/ha_mtls_broker_test.c`, `.gitignore` (already ignores
`cert/tls_it/`), README sections that mention `cert/`.

**Goal.** Tests and scripts that need certificates generate them into an
ignored directory; `cert/*.key` and `cert/*.crt` leave the index.

**Constraint.** Depends on H2. Removing the files from the index does not
remove them from history; the plan states that and leaves history rewriting to
a human.

---

## Phase 1 — CAN foundation

### ARCH-10 CAN in the HAL

> **Status: done.** Implemented: `hal_can.h`
> (classic frames, 11/29-bit ids, remote frames, bounded non-blocking transmit
> with `HAL_ERR_QUEUE_FULL`, polled receive with timeout, up to 8 acceptance
> filters, bus state/counters, recovery), `HQ_HAL_CAN` (default `n`). Decision
> for the open point "callback or polled read": **polled**, so the same API
> fits an ISR-fed FreeRTOS task and a reader thread and the HAL never owns a
> thread. Each platform has one dispatcher and a table of backends
> (`hal_can_backend.h`): POSIX = in-process virtual bus (`loop[:name]`) and
> Linux SocketCAN (`vcan0`, `can0`, `slcan0`), selected per controller with
> `hal_posix_can_bind()` or `HQ_CAN<n>_IFACE`; ESP-IDF = on-chip TWAI
> (`esp_driver_twai` node API, controller 0, pins `HQ_HAL_CAN_TWAI_TX_GPIO` /
> `_RX_GPIO`, default 17/18; GPIO16/17 are PSRAM on WROVER boards). Controller
> 1 is reserved for an external MCP2515 backend (`HAL_ERR_NOT_SUPPORTED` until
> it exists). The TWAI driver queues a pointer to the frame, so the backend
> keeps a pool of frame slots released in `on_tx_done`; acceptance filters
> are applied in software on the receive side. Tests: `hal_can_tests`
> (virtual bus, 33 cases), `hal_can_socketcan_tests` (13 cases, exit 77 =
> skipped when the interface is missing; `HQ_TEST_CAN_IFACE` selects it;
> frames that other nodes put on a live bus are skipped, and transmit retries
> on `HAL_ERR_QUEUE_FULL`, so the tests pass on `can0` with traffic),
> `hal_can_twai_tests` (25 cases: the real ESP dispatcher and backend on the
> host against a driver test double; one regression case checks that a frame
> is queued once even when the driver returns a stale frame on an empty
> buffer). ESP profile: `defconfig/esp_can.defconfig`. Wiring and bring-up:
> `docs/CAN.md`.
>
> **Bench validation (ESP32-WROOM-32 + Waveshare CAN module, 500 kbit/s):**
> TX on GPIO5, RX on GPIO4. Heartbeat frames from the ESP reach the host and
> an echo request gets its reply; the SocketCAN tests pass 13/13 on a live
> `can0` (CANable 2.0, slcan) with the ESP as the other node. The defaults
> 17/18 in Kconfig are unchanged; the board-specific pins live in the
> `esp_can` defconfig. GPIO25/26 did not receive on this board. Frame
> duplication found during bring-up (one frame read per receive callback
> loop) is fixed and covered by the regression case.
>
> **Review 2026-12-18.** The TWAI driver callbacks call flash-resident OSAL
> code, so `hal_can_twai.c` now refuses to build with
> `CONFIG_TWAI_ISR_CACHE_SAFE` instead of crashing during a flash write.

**Problem.** `src/hal/hq_hal/include` offers GPIO and PWM only. Two of the
four product families need CAN.

**Goal.** A `hal_can.h` API with three backends: ESP-IDF (TWAI driver), POSIX
(Linux SocketCAN, usable with a `vcan` interface), and an in-process loopback
used by unit tests.

**Read first.** `src/hal/hq_hal/include/hal_gpio.h`, `hal_types.h` (status
codes, naming), `src/hal/hq_hal/posix/hal_posix_inspect.h` (how the POSIX
backend is made observable for tests), `src/hal/hq_hal/CMakeLists.txt`,
`tests/hal/`, `tests/hal_esp/` (how an ESP driver is tested against a mock on
the host).

**API must cover.**
- Open/close a controller by index with bitrate and mode (normal,
  listen-only, loopback).
- Classic CAN frames with 11-bit and 29-bit identifiers. J1939 needs 29-bit;
  CANopen uses 11-bit.
- Non-blocking transmit with a bounded queue and a clear "queue full" result.
- Receive delivery to the layer above. Decide between a callback from the
  driver context and a polled read; the choice must work from an ISR-fed
  FreeRTOS task on ESP and from a reader thread on POSIX.
- Acceptance filters.
- Bus state (error-active, error-passive, bus-off), error counters, and a
  recovery request after bus-off.

**Open points for the architect.**
- CAN FD: recommended to leave room in the frame struct (length field wider
  than 8) but implement classic frames only.
- The HAL layer may depend on `core` only. If the receive path needs a queue,
  use the OSAL queue.
- Kconfig: add `HQ_HAL_CAN` (default `n`) so images without CAN do not
  compile the driver.

**Done when.** The loopback backend passes unit tests on the host; the POSIX
backend has a test that is skipped with a clear message when no `vcan`
interface exists; the ESP backend compiles in an ESP profile and has a
mock-based host test following `tests/hal_esp/`.

### ARCH-11 Fieldbus layer and the `hq_can` service

> **Status: done.** `src/fieldbus/hq_can` (`HQ_CAN`, default `n`, needs
> `HQ_HAL_CAN`), enabled in `posix.defconfig`. The instance is a caller-owned
> `hq_can_t` (static storage, fixed consumer table of
> `CONFIG_HQ_CAN_MAX_CONSUMERS`), every call takes the handle; the only shared
> state is a lock-free "one owner per controller" table that
> `hq_can_find()` exposes for diagnostics. One receive task per instance reads
> the HAL and runs the consumer callbacks. Bus-off policy: bounded recovery
> (`recovery_max_retries`, back-off n x `recovery_backoff_ms`), then
> `HQ_CAN_HEALTH_FAILED` until `hq_can_recover()`; the budget returns after
> `recovery_stable_ms` of error-active. Commands: `can status|send|dump`
> (`docs/HQ_CMD.md`). Tests: `hq_can_tests` (33 cases on the virtual bus;
> ASan/UBSan/TSan clean). The virtual bus got one more test hook,
> `hal_posix_can_loopback_set_recover_fails()`. HAL acceptance filters are
> not used by the service yet: dispatch is in software, which is enough until
> a controller with a small hardware filter bank is on a busy bus.
>
> **Bench check (2026-12-18).** The ESP demo `examples/esp/can_demo` runs
> `hq_can` on controller 0 with a heartbeat, an echo and the `hq_cmd` shell.
> On the bench (ESP32 + Waveshare module, CANable on `can0`), `can status`,
> `can send` (standard and extended id) and `can dump` work from the CLI on
> the ESP itself. Commands and results:
> `.claude/skills/esp32-can-bench/reference/bench-notes.md`.
>
> **Review 2026-12-18.** Fixed: the instance state is atomic (read by sending
> tasks while start/stop write it); `hq_can_start()` marks the instance running
> and healthy before the receive task exists, so the task's first supervision
> is not overwritten and a consumer may send from the first frame;
> `recovery_max_retries = 0` reports `FAILED` at the bus-off instead of after
> one back-off; `can dump` takes its duration in decimal milliseconds and runs
> one dump at a time. Added: the negative config
> `can_service_without_hal_can.defconfig` and a Kconfig symbol test (§2.2
> step 6). Known limit: `hq_can_find()` hands the `can` commands a pointer
> that is not protected against a concurrent `hq_can_stop()`/`hq_can_deinit()`
> of that instance; products that stop the bus at run time must not run the
> `can` commands at the same moment.

**Problem.** The `fieldbus` layer exists in `tools/layers.yml` and has no
component.

**Goal.** `src/fieldbus/hq_can`: the service that protocol stacks and
applications use instead of the HAL directly.

**Read first.** `src/connectivity/hq_net/` (service + backend pattern to
mirror), `tools/layers.yml` (fieldbus may depend on `core` and `hal`),
ARCH-10's resulting header.

**Responsibilities.**
- Own the controller: start, stop, bus-off recovery policy with bounded
  retry.
- Dispatch received frames to registered consumers by identifier and mask,
  with a fixed-size consumer table (no allocation).
- Serialise transmit from several tasks.
- Expose bus health and counters for diagnostics.
- Take a context/handle argument in every call so a gateway with two CAN
  buses is possible. Do not repeat the process-wide singleton used by
  `hq_net` and `mqtt_app`.

**Also.** Optional `hq_cmd` commands (`can status`, `can send`, `can dump`)
following `src/tools/hq_cmd/commands/` and its conditional sources.

**Done when.** Component is registered (see §2.2), a `posix` profile enables
it, unit tests run over the loopback backend, `check_deps.py --strict` is
clean.

**Depends on.** ARCH-10.

### ARCH-12 Reference: escape-room gateway and one puzzle node, end to end

> **Status: done.** `examples/escape_room` (README with the CAN layout and the
> "Findings" section): `escape_room_lib` (`er_proto` holds the whole
> provisional layout, `er_node`, `er_gateway`), two POSIX mains, profiles
> `escape_room_node` (no Wi-Fi, no MQTT) and `escape_room_gateway`. The test
> `escape_room_tests` (ASan/UBSan/TSan clean) runs a gateway and two nodes on
> the virtual bus and checks node state to MQTT, command to node state, and
> heartbeat loss to the node's fail-safe. Also run by hand on the bench `can0`
> against a local mosquitto. Eight findings for ARCH-22/ARCH-30 are in the
> README; the main ones: no retain flag in `mqtt_app_post_data`, a blocking
> `mqtt_app_subscribe` that cannot run in the connect callback, MQTT only with
> `HQ_NET`+`HQ_WIFI`, no wall clock for `ts`/`expires_at`, and no lifecycle
> gate for the CAN side. Not done: the ESP build of the two apps (POSIX only).

**Problem.** `hq_puzzle` is not used by anything. Nothing proves that the
platform pieces compose into the escape-room product.

**Goal.** Two example applications that run on POSIX over a `vcan` interface
(and over the loopback backend in an automated test):

- **Puzzle node**: one `hq_puzzle_gpio_input` instance, `hq_safety` heartbeat
  supervision, reports state changes and accepts start/stop/reset/solve over
  CAN.
- **Gateway**: tracks N nodes, sends the game-master heartbeat, bridges each
  node's state and commands to MQTT using the topic contract in
  `contracts/mqtt.asyncapi.yaml`.

**Read first.** `src/domain/hq_puzzle/include/*.h`,
`src/domain/hq_safety/include/hq_safety.h`, `contracts/devices/puzzle_rfid.yaml`,
`contracts/mqtt.asyncapi.yaml`, `docs/CONTRACTS.md`,
`examples/smart_home_ha/` (structure of a product-style example and its smoke
test), `src/core/hq_app_services/include/hq_app_state.h`.

**Constraints.**
- Use a deliberately small provisional CAN message layout, documented in the
  example README, and isolated in one source file so ARCH-13 can replace it
  with CANopen. Do not grow it into a protocol.
- Add defconfigs `escape_room_gateway` and `escape_room_node`. The node
  profile has no Wi-Fi, no MQTT, no integration.
- Platform components are not modified to make the example work. Every place
  where the example has to work around the platform is recorded in a
  "Findings" section of the example README. Those findings are input for
  ARCH-22 and ARCH-30.

**Done when.** An automated host test starts both sides on the loopback
backend and checks: node state reaches the gateway; a gateway command changes
the node state; loss of the gateway heartbeat triggers the node's fail-safe
policy.

**Depends on.** ARCH-11. Works best after ARCH-02.

### ARCH-13 CANopen for the escape room

> **Status: done (H4: CANopenNode adopted).** `third_party/CANopenNode`
> (submodule, Apache-2.0 - compatible), component `src/fieldbus/hq_canopen`
> (`HQ_CANOPEN`, driver on `hq_can`), object dictionary
> `examples/escape_room/canopen/OD.c` (hand-adapted from the DS301 example).
> The escape-room node is a CANopenNode device: NMT boot-up/heartbeat, TPDO1
> status (`0x180+id`), RPDO1 command (`0x200+id`), SDO parameters (`0x2000`
> liveness timeout, `0x1017`). The gateway starts nodes with NMT and decodes the
> TPDOs; the game-master heartbeat is the CANopen heartbeat of node 100.
> Tests: 15 in `escape_room_tests` (boot-up and NMT gating, RPDO refused in
> pre-operational, SDO upload/download, plus the previous 13 end-to-end cases;
> node B is a wire-level stand-in because a process holds one CANopenNode
> instance). Not done: generating the OD from `contracts/` (ARCH-21 gave the
> entity table, not the OD), node-id assignment strategy (LSS), storage, a full
> NMT master in the gateway, hardware run on the bench. Known limit: one
> CANopen node per process (global OD). Known limits from review: one RPDO has
> a single receive slot, so two commands closer together than a node step
> coalesce (the last wins); NMT reset-node/reset-communication are acknowledged
> but not acted on; SDO writes to communication objects (0x14xx/0x16xx/0x18xx/
> 0x1A00) persist in the process-global OD across `er_node_init`; 0x2000 is
> writable but not yet wired to `hq_liveness`.

**Goal.** Replace the provisional layout from ARCH-12 with CANopen: NMT,
heartbeat, PDO for puzzle state and commands, SDO for configuration
parameters. Node id assignment strategy is part of the plan.

**Read first.** The findings from ARCH-12, `contracts/devices/schema.json`,
`docs/CONTRACTS.md` §"parameters" (the contract already anticipates an
object-dictionary mapping).

**Open points.** Stack choice (H4). Whether the object dictionary is
generated from `contracts/devices/*.yaml` by `tools/codegen` (recommended, see
ARCH-21). Licence compatibility of an adopted stack.

**Depends on.** ARCH-12, H4.

### ARCH-14 J1939 for agricultural controllers

> **Status: core done, PGNs open (owner decision 2026-12-18: variant A, the
> mechanism without a PGN catalogue).** `src/fieldbus/hq_j1939` (`HQ_J1939`,
> default `n`, needs `HQ_CAN`; in `posix.defconfig`): address claim with
> contention (lower NAME wins, arbitrary-address move, cannot-claim, answer to
> the request for address claim), `hq_j1939_send()` / `on_message` /
> `hq_j1939_request()`, transport protocol BAM and RTS/CTS up to
> `CONFIG_HQ_J1939_MAX_MESSAGE` (default 256, protocol limit 1785) with T1-T4
> timeouts, abort and bad-sequence handling; one outgoing and
> `CONFIG_HQ_J1939_RX_SESSIONS` incoming sessions. Time advances in
> `hq_j1939_poll()` (at least every 10 ms). Tests: `hq_j1939_tests` (12 cases,
> fake protocol clock, virtual bus) and the negative config
> `j1939_without_can`. Not done: the list of PGNs of the first product (needs a
> product and its specification), DM1 diagnostics, retransmission after a lost
> data packet (the receiver aborts), more than one outgoing transfer at a time,
> ISOBUS.

**Goal.** `src/fieldbus/hq_j1939`: address claim, PGN transmit/receive,
transport protocol (BAM and RTS/CTS) for multi-packet messages, on top of
`hq_can`. ISOBUS (ISO 11783) is a separate, later package.

**Open points for the architect.** Which PGNs the first product needs — ask
the human; do not implement a catalogue speculatively. The plan must state
explicitly that the platform provides communication and I/O building blocks
and is not a functional-safety element.

**Depends on.** ARCH-11.

---

## Phase 2 — Integrations

### ARCH-20 Let the product supply its entity set

> **Status: done.** `hq_integration_config_t` takes `entities` / `entity_count`
> (`hq_integration_entity_t`: id, name, kind sensor/binary sensor/light, state
> path, on value, unit, device/state class, command, optional level and colour
> path+command). `rgb_light` and `HQ_INTEGRATION_LIGHT_*` are gone; the lamp set
> lives in `examples/common/smart_home_entities.h`. The Home Assistant wire
> format is unchanged (existing discovery tests and the smoke test pass).
> Deviations: `grep -i light` is not empty (the `LIGHT` entity kind and doc
> examples remain; no light-specific constant or field). `ha_discovery.c` emits
> `device_class` only for sensors (pre-existing; not changed to keep the wire
> format). Migration: pass `entities` instead of `rgb_light`.

**Problem.** The integration contract has one product compiled into it:

- `hq_integration.h` contains `rgb_light` in `hq_integration_config_t`,
  `HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX`, `HQ_INTEGRATION_LIGHT_COLOR_MAX`, and
  documents a fixed "platform state document" (light, uptime, online).
- `src/integrations/hq_homeassistant/ha_integration.c` holds the entity table
  as a file-static array (`s_entities`, `s_light_rgb`).

A puzzle node or a machine controller cannot describe itself to Home
Assistant without editing the platform.

**Goal.** The application passes its entity descriptors to the integration at
init. The integration contract contains no entity-specific constant or field.

**Read first.** `src/integrations/hq_integration/include/hq_integration.h`
(all of it), `src/integrations/hq_homeassistant/include/ha_discovery.h`
(`ha_discovery_entity_t` is already generic), `ha_integration.c`,
`src/integrations/hq_thingsboard/tb_integration.c`,
`examples/smart_home_ha/smart_home_ha.c`,
`examples/smart_home_button/smart_home_button.c`, `tests/hq_homeassistant/`,
`docs/adr/0002-ha-product-enablement.md` (the reasoning behind the current
ownership rules — keep the TLS and last-will ownership as it is).

**Open points for the architect.**
- Define an integration-neutral entity descriptor (id, kind, value path in the
  state document, unit, command name, value range). Home Assistant maps it to
  discovery documents; ThingsBoard may ignore most of it.
- Where the current lamp entity set goes: recommended, a small helper in the
  smart-home examples (or a shared `examples/common` source), not in the
  platform.
- `MQTT_APP_MESSAGE_MAX_LEN` and the discovery buffer bounds are sized for the
  current entity set (see `src/connectivity/hq_mqtt/Kconfig` and the bounds in
  `ha_discovery.h`); state how they are derived when the set is variable.

**Constraints.** The wire format seen by Home Assistant for the existing
smart-home example must not change (the discovery payload sizes are pinned by
tests). This is an API break for products; the plan includes a short
migration note.

**Done when.** `grep -i light src/integrations/hq_integration` returns
nothing; both smart-home examples pass their smoke tests unchanged on the
wire.

### ARCH-06 Reduce the ThingsBoard demo set (later)

> **Status: done.** Removed `thingboard_telemetry_attributes_demo`,
> `thingboard_attributes_demo` and `thingboard_rpc_demo` (ESP projects, POSIX
> targets, shared sources, READMEs, CI matrix entries). Their behaviour is
> covered by `tests/thingsboard/tb_tests_telemetry.c` and
> `tb_tests_attributes_rpc.c`, and used end to end by `thingboard_rgb_lamp`.
> Kept: firmware update, provisioning, claiming, TLS (each documents something
> unique) and `thingboard_rgb_lamp`, plus the two product-style examples.

**Problem.** `examples/` contains 12 ThingsBoard demos, each with an ESP-IDF
project and most with their own README. They exercise `tb_*.h` directly rather
than `hq_integration.h`.

**Goal.** Keep the demos that document something unique (firmware update,
provisioning/claiming, TLS) and one product-style example per integration
(`smart_home_button`, `smart_home_ha`). Fold the rest into tests.

**Start after** ARCH-20, because the example set should demonstrate the
revised integration contract.

### ARCH-21 Generate entity descriptors from `contracts/`

> **Status: done.** Contracts can carry what discovery needs with one small
> addition: an optional `integration` block (light mapping) on an entity.
> `tools/codegen` emits `hq_contract_<id>_integration_entities` (opt-in via
> `HQ_CONTRACT_INTEGRATION_ENTITIES`) into the build directory; see
> docs/CONTRACTS.md 3.1.1. `hq_homeassistant_tests` accepts the table generated
> from `rgb_lamp.yaml`. Limits: no colour mapping, bool fields not exposed. The
> smart-home example keeps its hand table because its state document
> (`light.on`, `uptime_ms`) is not that of `rgb_lamp.yaml`; changing it would
> change the wire format.

**Problem.** Two device models exist side by side. `contracts/devices/*.yaml`
with `tools/codegen` is used only by `examples/common/contract_demo.c`. Home
Assistant discovery is written by hand.

**Goal.** `contracts/devices/<id>.yaml` is the source for the entity table
introduced in ARCH-20. `tools/codegen` emits it as a C header (const data).

**Read first.** `docs/CONTRACTS.md`, `contracts/devices/schema.json`,
`contracts/devices/rgb_lamp.yaml`, `tools/codegen/*.py`, `cmake/codegen.cmake`,
`tests/tools/test_codegen.py`.

**Constraints.** Generated files go to the build directory, never into the
source tree. A product keeps its contract in its own repository; the codegen
entry point must accept a path outside `hq_platform`.

**Fallback.** If the architect concludes the contracts cannot carry what
discovery needs without large schema growth, the plan says so and proposes
removing `contracts/` and `tools/codegen` instead. Keeping both models
unconnected is the one outcome to avoid.

**Depends on.** ARCH-20.

### ARCH-22 Sub-devices: one gateway, many logical devices

> **Status: done for Home Assistant; ThingsBoard not implemented.**
> `hq_integration_add_child / remove_child / set_child_online /
> publish_child_state / on_child_command` (child = id, name, entities;
> `HQ_INTEGRATION_CHILDREN_MAX` 8). Single-device use is unchanged. In Home
> Assistant each child is its own device (`via_device` = gateway) with its own
> state, availability and command topics; availability is driven by the
> application (fieldbus heartbeat), starts offline, and is republished with the
> discovery after a reconnect; the gateway keeps the one last will. Discovery
> of a child is built on demand from the product's entity array (no per-child
> template buffers). Limits: one command subscription per device, so
> gateway + children must fit `MAX_SUBSCRIPTIONS` (10) of `mqtt_app` - i.e. at
> most 8 children plus the gateway filter; `mqtt_app` messages stay bounded by
> `MQTT_APP_MESSAGE_MAX_LEN`. `mqtt_app_post_data` cannot retain, so a removed
> child's discovery is cleared with an empty payload that the broker does not
> keep. ThingsBoard returns `HQ_INTEGRATION_ERR_UNSUPPORTED` (gateway MQTT API
> not implemented; needs its own task). Review notes kept as known limits:
> children stay "available" in Home Assistant if the gateway dies (no
> two-topic availability yet); child API from one application thread; child
> discovery/availability is posted from the application thread and resumes over
> several calls because the `mqtt_app` command queue holds 8 messages.

**Problem.** The integration API is a process-wide singleton for exactly one
device: `hq_integration_publish_state(const char *state_json)` has no device
argument. The Kconfig choice allows one integration per image. An escape-room
gateway represents N puzzle nodes behind one broker session.

**Goal.** The contract can address a child device. Home Assistant: each child
is its own device with `via_device` pointing at the gateway and its own
state, availability and command topics. ThingsBoard: the gateway MQTT API
(connect/disconnect child, telemetry and RPC per child).

**Read first.** The findings recorded by ARCH-12, `hq_integration.h`,
`ha_discovery.h` (`ha_discovery_device_t`), `tb_client.c`, `tb_rpc.c`,
`contracts/mqtt.asyncapi.yaml` (topic contract `hq/v1/<site_id>/<device_id>/...`).

**Open points for the architect.**
- Shape of the API: a device handle or id parameter on publish, command and
  availability. Keep the single-device case as simple as it is today.
- Child availability is driven by the fieldbus (node heartbeat lost), not by
  the MQTT last will, which covers the gateway only.
- "One integration per image" stays as it is unless a concrete product needs
  two at once; do not design for it speculatively.
- `mqtt_app` remains a single session. Confirm its subscription table and
  message-size bound scale to N children and say what the limit is.

**Depends on.** ARCH-20, ARCH-12.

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

### ARCH-32 Extension point for product Kconfig and product components

> **Status: done (host/POSIX).** `HQ_PRODUCT_DIR` -> `osource` of the
> product Kconfig, product `CMakeLists.txt` included after `src/`
> (`hq_register_component` with an absolute DIR), and `check_deps.py
> --extra-src/--extra-layers`. Documented in docs/PRODUCT_EXTENSION.md, pinned
> by `tests/tools/test_product_extension.py` (builds a product outside the
> repository). Not done: an ESP-IDF root-project hook (ESP products keep the
> `external_consumer_demo` pattern). The product layer is chosen by the
> product's own layer file; the platform ships no `product` layer.

**Problem.** `cmake/configure.cmake` reads only `${HQ_REPO_ROOT}/Kconfig`, and
`cmake/hq_components.cmake` is a closed list. A product repository can supply
a defconfig but cannot declare its own symbols or register its own component
with the same gating and checks.

**Goal.** A product, living outside this repository, can add a Kconfig
fragment and register components through a documented entry point, and can
run `check_deps.py` over platform plus product with its own layer file.

**Read first.** `cmake/configure.cmake`, `scripts/genconfig_cmake.py`,
`scripts/validate_config.py`, `cmake/hq_components.cmake`,
`examples/esp/external_consumer_demo/CMakeLists.txt` (today's consumer
pattern), `docs/HQ_PLATFORM_BUILD_SYSTEM.md`, `docs/KCONFIG_GUIDE.md`,
`tools/check_deps.py`.

**Open points for the architect.**
- Mechanism: recommended, an optional variable (for example
  `HQ_PRODUCT_KCONFIG`) that the root Kconfig sources through an environment
  variable, since Kconfig cannot take a dynamic path otherwise.
- Product components belong to a new top layer (for example `product`) that
  may depend on every platform layer; no platform layer may depend on it.

**Done when.** `external_consumer_demo` (or a new host-buildable example)
defines one product Kconfig symbol and one product component without editing
any file under `hq_platform/`.

### ARCH-33 Rename `hq_safety`

> **Status: done (H6: `hq_liveness`).** Component, directory, Kconfig symbol
> (`HQ_LIVENESS`), API prefix (`hq_liveness_*`), tests (`hq_liveness_tests`,
> label `liveness`) and the escape-room example renamed in one step; the
> paragraph on what the platform does and does not claim is in
> `docs/ARCHITECTURE.md`. `mqtt_app_set_safety_callbacks` and the `hq_app_state`
> safe-off state are out of scope (different concepts, kept). History in
> `docs/archive/` still says `hq_safety`.

**Problem.** The component is a heartbeat watchdog with a manual-mode flag and
a timeout policy. For agricultural machinery the name suggests functional
safety (ISO 25119), which the platform does not provide.

**Goal.** Rename the component, its Kconfig symbol, its API prefix and its
tests (default name `hq_liveness`, see H6). Add one paragraph to
`docs/ARCHITECTURE.md` stating what the platform does and does not claim
regarding safety.

**Constraints.** Mechanical rename in one step; follow §2.2. `mqtt_app.h` has
an unrelated `mqtt_app_set_safety_callbacks` — decide whether it is in scope
and say so.

**Depends on.** H6.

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

## 4. Explicitly not planned

- New HAL peripherals (UART, ADC, I2C, SPI) without a product that needs
  them. Add each with its first consumer.
- Running two integrations in one image.
- An STM32 or NXP port before H5 is answered.
- ISOBUS, before J1939 (ARCH-14) is in use.
