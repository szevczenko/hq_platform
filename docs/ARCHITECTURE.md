# HQ Platform Architecture

Status: implementation of the target layout, final state of the migration
(M6). This document is the current description of the architecture; the
migration records it came from are kept in `docs/archive/` (`MIGRATION_PLAN.md`,
sections 2, 3 and 6).

This document describes the layer tree that the repository implements today,
the dependency matrix that is enforced by `tools/check_deps.py --strict`, and
the profiles that compose an image out of the layers.

## 1. Layer tree

Components are grouped by architectural layer. A component is always a build
unit (`hq_<name>` in both the POSIX and the ESP-IDF build); the layer
directories only organise the tree.

```text
hq_platform/
├─ core/            hq_osal, hq_storage, hq_app_services
├─ hal/             hq_hal
├─ io/              hq_input, hq_output
├─ domain/          hq_liveness, hq_entity, hq_entity_blocks, hq_puzzle
├─ connectivity/    hq_wifi, hq_mongoose, hq_net, hq_mqtt, hq_ota_http,
│                   hq_wifi_provisioning
├─ integrations/    hq_integration (contract), hq_thingsboard,
│                   hq_homeassistant, hq_nodered, hq_can_gateway,
│                   hq_entity_mqtt, hq_entity_canopen
└─ tools/           hq_cmd
```

The paths below `src/` are the ones that exist in this tree:

| Layer | Component directories |
| ----- | --------------------- |
| core | `src/core/hq_osal`, `src/core/hq_storage`, `src/core/hq_app_services` |
| hal | `src/hal/hq_hal` |
| fieldbus | `src/fieldbus/hq_can`, `src/fieldbus/hq_j1939`, `src/fieldbus/hq_canopen` |
| io | `src/io/hq_input`, `src/io/hq_output` |
| domain | `src/domain/hq_liveness`, `src/domain/hq_entity`, `src/domain/hq_entity_blocks`, `src/domain/hq_puzzle` |
| connectivity | `src/connectivity/hq_wifi`, `src/connectivity/hq_mongoose`, `src/connectivity/hq_net`, `src/connectivity/hq_mqtt`, `src/connectivity/hq_ota_http`, `src/connectivity/hq_wifi_provisioning` |
| integrations | `src/integrations/hq_integration`, `src/integrations/hq_thingsboard`, `src/integrations/hq_homeassistant`, `src/integrations/hq_nodered`, `src/integrations/hq_can_gateway`, `src/integrations/hq_entity_mqtt`, `src/integrations/hq_entity_canopen` |
| tools | `src/tools/hq_cmd` |

The I/O layer provides debounced inputs and `hq_output`, which drives one HAL
GPIO or PWM channel with a percentage level, runtime electrical inversion and
caller-polled pulses. Its interface has its own status and pin types, so a
caller does not see the HAL through it.

**What the platform claims about safety.** `hq_liveness` is a heartbeat
watchdog with a manual-mode flag and a fail-safe / fail-secure timeout policy;
`hq_can`, `hq_j1939` and `hq_canopen` are communication building blocks and `hq_puzzle` is
game logic. No component of the platform is a functional-safety element, and
the platform makes no claim to ISO 25119, ISO 13849 or IEC 61508. A product that
needs one must provide it outside the platform. (`hq_app_state` has its own
"safe-off" state; that is a lifecycle state, not a safety claim.)

The domain layer is populated by `hq_liveness` (heartbeat watchdog, manual mode,
timeout policy), `hq_entity` (contract-generated entity descriptors and typed,
allocation-free state access), `hq_entity_blocks` (input events, output commands,
fail-safe behavior and RFID presentation events over injected I/O drivers) and
`hq_puzzle` (escape-room puzzle API: C vtable, state machine, static puzzle list
and startup configuration loading). A domain component may use only the core and
io interfaces; channels, storage, clock and transport are injected by the profile.

The fieldbus layer is populated by `hq_can` (the CAN service: controller
ownership, dispatch to consumers by identifier and mask, serialised transmit,
bus-off recovery policy, health counters; one instance per bus) and by
`hq_j1939` (SAE J1939: address claim, PGN transmit and receive, multi-packet
transport protocol BAM and RTS/CTS; no PGN catalogue; a communication building
block, not a functional-safety element) and by `hq_canopen` (CANopen driver
for the CANopenNode stack from `third_party/CANopenNode`, on top of `hq_can`;
the object dictionary belongs to the product). The other protocol components of
the C4 target model are not there yet:

* **fieldbus** — `hq_isobus`, `hq_update_can`, deferred to the CAN task plan. They are built on `hq_can`, not on the HAL.

No layer directory is created for a layer without components.

## 2. Dependency matrix

Dependencies point downwards only. The matrix below is the normative one; it is
enforced by `tools/check_deps.py` from `tools/layers.yml`:

| from \ to | core | hal | io | domain | connectivity | fieldbus | integrations |
| --------- | ---- | --- | -- | ------ | ------------ | -------- | ------------ |
| core | – | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ |
| hal | ✓ | – | ✗ | ✗ | ✗ | ✗ | ✗ |
| io | ✓ | ✓ | – | ✗ | ✗ | ✗ | ✗ |
| domain | ✓ | ✗ | ✓ | – | ✗ | ✗ | ✗ |
| connectivity | ✓ | ✓ | ✗ | ✗ | – | ✗ | ✗ |
| fieldbus | ✓ | ✓ | ✗ | ✗ | ✗ | – | ✗ |
| integrations | ✓ | ✗ | ✗ | ✓ | ✓ | ✓ | – |

`✓` means "may depend on"; `✗` means "must not depend on". A component may
always depend on a component of its own layer.

Consequences visible in the current tree:

* `hq_osal` has no dependency on connectivity: HTTP OTA lives in
  `hq_ota_http`, not in the OSAL.
* `hq_mqtt` depends on the network service (`hq_net`) and on its selected
  transport backend (`hq_mongoose` today); the integration depends on the
  MQTT client, never the other way round.
* `hq_thingsboard`, `hq_homeassistant` and `hq_nodered` are the three
  integration implementations of the same contract (`hq_integration`,
  header-only and dependency-free). The `HQ_INTEGRATION` choice makes them
  mutually exclusive, so an image contains exactly one implementation. All
  three sit above
  `hq_mqtt`, which owns the two transport capabilities they compose: the
  verified-TLS apply (`mqtt_config_apply_verified()`) and the broker last will
  (`mqtt_app_set_will()`). The Home Assistant adapter is the single owner of
  both — it applies the `hq_integration_config_t` TLS material itself and
  registers the availability will — so an application publishes only its state
  document and answers commands (see the platform README, "Home Assistant
  integration contract", and `docs/archive/0002-ha-product-enablement.md`).
* `hq_nodered` is the Node-RED bridge: it speaks the `hq/v1` topic contract
  (`meta`, `availability`, `state`, `event`, `cmd/+` and the game-controller
  heartbeat of `hq/v1/<site_id>/<room_id>/gm/heartbeat`). The session half of
  the contract is implemented — the availability last will, the retained
  `meta`, `availability` and `state` documents on every connect (the state
  document wrapped into the `state_payload` envelope), the persistent command
  subscription with the `command_payload` envelope and its result on
  `.../cmd/<name>/res`, and `READY` once `meta` is published. Each child has
  its own command subscription, and a subscription the broker refuses is
  counted in the integration status. A removed child keeps its slot until the
  broker acknowledged the clears of its retained topics
  (`mqtt_app_publish_tracked()`), and retries run on a task of the component
  that its timer only wakes. A command is
  idempotent: the last `HQ_NODERED_COMMAND_WINDOW` `command_id` values (default
  16) are kept with their results and a duplicate is answered from the window,
  and a command whose `expires_at` lies in the past is rejected with code
  `expired` once a controller heartbeat has given the device a wall clock
  (before it the expiry is not checked). With a `room_id` configured it
  subscribes to the game-controller heartbeat of that room, validates the
  payload, moves the wall clock and delivers it to the registered handler.
  Events are published as `event_payload` documents (QoS 1, not retained) with
  a monotonic `seq` and an `event_id` of `<boot id>-<seq>`, and an OSAL timer
  publishes the `health` document (QoS 0, not retained) every
  `HQ_NODERED_HEALTH_PERIOD_S` seconds (default 30, 0 switches it off) with the
  uptime, the reconnect count and, on a platform that reports one
  (`osal_task_get_free_heap_bytes()`), the free heap. Child devices answer
  `HQ_INTEGRATION_ERR_UNSUPPORTED` until their work package lands (see
  `src/integrations/hq_nodered/README.md`).
* `hq_entity_mqtt` connects one `hq_entity` device to `hq_integration`. Its
  transport callbacks only fill bounded single-producer rings; the stepping
  task dispatches commands, publishes their deferred results, forwards events
  and publishes a complete JSON state document whenever its contents change.
  Controller heartbeats are also consumed by the stepping task and handed to an
  application callback; the adapter has no timeout of its own and only the
  `game` command makes the game active. A result that cannot be published is
  kept for a later step.
* `hq_entity_canopen` connects one `hq_entity` device to a contract-generated
  CANopen object dictionary and owns its CANopenNode instance. State changes
  update OD entries and request TPDOs, command triggers queue dispatch into the
  stepping task, parameter writes use entity validation and SDO abort codes,
  and events update per-entity sequence records. The caller supplies the CAN
  service, node ID, identity values and serial number.
* `hq_cmd` is diagnostic tooling. `tools/layers.yml` gives the tools layer
  access to every layer below it (the CLI exposes the commands of the modules
  the configuration enables), and no layer may depend on tools, so the graph
  stays acyclic. The C4 model has no tools row; this is the implementation
  rule that keeps `hq_cmd` at the top of the stack.

### Enforcement

1. **Kconfig** expresses the same direction with `depends on`/`select`. A
   configuration that enables a component without its dependencies is
   rejected by `scripts/validate_config.py` during `cmake/configure.cmake`,
   before anything is built (for example `HQ_MQTT=y` without `HQ_NET`, or an
   integration without MQTT).
2. **`tools/layers.yml`** maps every component to a layer and lists the
   allowed target layers. `tools/check_deps.py --strict` parses the component
   build descriptions and `#include` directives and fails on cycles, on
   undeclared includes and on a dependency that crosses the matrix the wrong
   way. It runs in CI and in `scripts/check_profiles.sh`.
3. **`cmake/hq_components.cmake`** is the single component registry. It
   registers only components enabled by the configuration, so a disabled
   component is absent from both build branches rather than linked empty.

Adding a component means adding it to `tools/layers.yml`, to the Kconfig tree
and to the component registry, in that order; a missing layer entry is a
checker warning, a missing registry entry is a configure-time error.

## 3. Profiles

A profile is a `defconfig/<name>.defconfig` file. It is the only place where
an image is defined: the Kconfig graph derives the component closure from the
selected platform, integration, backend and lifecycle gates, and the registry
builds exactly that closure.

`HQ_INTEGRATION_API` (the header-only integration contract) is enabled in
every profile. The full profiles select the ThingsBoard implementation through
`HQ_INTEGRATION_THINGSBOARD`; the `smart_home_ha` profiles select the Home
Assistant implementation through `HQ_INTEGRATION_HOMEASSISTANT`; the
`posix_nodered`, `escape_room_node_mqtt`, `escape_room_node_mqtt_esp`,
`escape_room_gateway` and `escape_room_gateway_esp` profiles select the Node-RED
bridge through `HQ_INTEGRATION_NODERED`; the no-network/core-only profiles
select `HQ_INTEGRATION_NONE`, so no integration component and none of its
integration-specific headers are built.

| Profile | Platform | Components enabled (besides the core) | Purpose |
| ------- | -------- | ------------------------------------ | ------- |
| `posix` | POSIX | `hq_can`, `hq_j1939`, `hq_canopen`, `hq_can_gateway`, `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_entity_mqtt`, `hq_entity_canopen`, `hq_puzzle`, `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_wifi_provisioning`, `hq_thingsboard`, `hq_cmd` | Full host image: tests and all POSIX demos, provisioning enabled |
| `posix_minimal` | POSIX | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_thingsboard`, `hq_cmd` | Full host image with Wi-Fi provisioning disabled |
| `posix_provisioning` | POSIX | same as `posix` without `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_entity_mqtt`, `hq_entity_canopen`, `hq_can_gateway`, `hq_puzzle` | Provisioning-focused host image and demo |
| `posix_no_net` | POSIX | —  | Production-like core image without a shell or any connectivity component |
| `posix_core_only` | POSIX | `hq_liveness`, `hq_puzzle`, `hq_cmd` | Reference core-only image and core unit-test profile |
| `escape_room_node` | POSIX | `hq_hal` (CAN), `hq_can`, `hq_canopen`, `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_input`, `hq_output`, `hq_entity_canopen` | Contract-generated multi-I/O node over CAN: no Wi-Fi, MQTT or gateway (`examples/escape_room`) |
| `escape_room_node_esp` | ESP32, ESP32-S3, ESP32-C6 | `hq_hal` (CAN), `hq_can`, `hq_canopen`, `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_input`, `hq_output`, `hq_entity_canopen`, `hq_cmd` | Standalone contract-generated multi-I/O CANopen node (`examples/escape_room/esp/node`); serial from the base MAC and I/O pins from Kconfig |
| `escape_room_gateway` | POSIX | `hq_hal` (CAN), `hq_can`, `hq_canopen`, `hq_can_gateway`, `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_input`, `hq_output`, `hq_entity_mqtt`, `hq_entity_canopen`, `hq_nodered`, `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt` | Escape-room gateway with its own entities and CAN child devices on Node-RED (`examples/escape_room`) |
| `escape_room_gateway_esp` | ESP32, ESP32-S3 | `hq_hal` (CAN), `hq_can`, `hq_canopen`, `hq_can_gateway`, `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_input`, `hq_output`, `hq_entity_mqtt`, `hq_nodered`, `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_cmd` | Standalone Wi-Fi/CAN gateway (`examples/escape_room/esp/gateway`); stored network/broker configuration, MAC-derived gateway ID and generated CAN child tables |
| `escape_room_node_mqtt` | POSIX | `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_entity_mqtt`, `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_nodered` | Contract-generated four-input/four-output node directly on MQTT, with HAL blocks and active-game heartbeat fail-safe (`examples/escape_room`) |
| `escape_room_node_mqtt_esp` | ESP32, ESP32-S3, ESP32-C6 | `hq_liveness`, `hq_entity`, `hq_entity_blocks`, `hq_input`, `hq_output`, `hq_entity_mqtt`, `hq_nodered`, `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_cmd` | Standalone Wi-Fi node (`examples/escape_room/esp/mqtt_node`); stored `hq_cmd` network/broker configuration and an ID from the base MAC |
| `posix_nodered` | POSIX | `hq_entity`, `hq_entity_mqtt`, `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_nodered` | Host image with the entity adapter and Node-RED bridge (`hq/v1` topic contract) |
| `esp` | ESP32 | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_thingsboard`, `hq_cmd` | Full ESP32 image, provisioning disabled |
| `esp_provisioning` | ESP32 | same as `posix_provisioning` (including `hq_wifi_provisioning`) | ESP32 image used by the provisioning demo |
| `esp_core_only` | ESP32 | `hq_cmd` | ESP32 counterpart of `posix_core_only` |
| `smart_home_wifi` | ESP32 | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_wifi_provisioning`, `hq_thingsboard`, `hq_cmd` | Smart-home image of `examples/smart_home_button` (ThingsBoard) |
| `smart_home_ha` | POSIX | `hq_wifi`, `hq_mongoose`, `hq_net`, `hq_mqtt`, `hq_ota_http`, `hq_wifi_provisioning`, `hq_homeassistant` | Home Assistant image of `examples/smart_home_ha` (MQTT discovery) |
| `smart_home_ha_esp` | ESP32 | same as `smart_home_ha` plus `hq_cmd` | ESP-IDF twin of `smart_home_ha`, pinned by `examples/smart_home_ha/esp` |

The core components enabled by every profile are `hq_osal`, `hq_storage`,
`hq_app_services`, `hq_hal`, `hq_input` and `hq_output`. The domain components
are opt-in and default to `n`. `hq_liveness`, `hq_entity` and `hq_puzzle` are pure
logic; `hq_entity_blocks` connects entities to the injected I/O interfaces.
`hq_entity_mqtt` is likewise opt-in and connects the entity runtime to the
integration contract; `hq_entity_canopen` connects it to a generated CANopen
OD. `posix` enables all four domain components and both entity adapters, and
`posix_core_only` enables `hq_liveness` and `hq_puzzle`, keeping
the domain unit tests (`ctest -L domain`) in the gate; the
latter profile runs `ctest -L unit`. The profile table lists the components each
profile enables. `hq_cmd` remains optional: the core-only profile ships it as
the diagnostic tool, `posix_no_net` and `smart_home_ha` leave it out, and the
ESP profiles enable it because the root ESP-IDF project builds the CLI demo.

The lifecycle gates are profile-level symbols, not components: `posix` and
the full ESP profiles enable the network, provisioning, TLS, sync and
heartbeat gates where their dependencies exist; `posix_no_net` and the
core-only profiles reach `ONLINE` through the heartbeat gate only (or
directly from configuration when it is disabled). `HQ_APP_GATE_SYNC` follows
`HQ_THINGSBOARD`; it cannot be enabled in a profile with
`HQ_INTEGRATION_NONE`.

### Profile gate

`scripts/check_profiles.sh` builds every defconfig in `defconfig/` (POSIX
always, ESP-IDF profiles when `IDF_PATH` is exported), runs the core unit
tests for the core-only profiles, and requires every configuration in
`tests/config_negative/` to be rejected with the expected message. The final
expected gate result without ESP-IDF is **34 passed, 0 failed, 15 skipped**
(the fifteen skipped checks are the fourteen ESP profile/target builds and the
ESP `core_cli` build; the last full run with ESP-IDF predates the escape-room
ESP profiles); the recorded results are in
`docs/archive/MIGRATION_BASELINE.md`. The broker-backed half of the verification
is `scripts/validate_broker_integration_tests.sh`, which runs the seven broker
binaries (MQTT functional, the two will suites, the Home Assistant light suite,
the Home Assistant mTLS suite and the two ThingsBoard suites) against local
containers and reports missing infrastructure as NOT RUN.

### Image sizes

The ESP-IDF application images built by the gate on `esp32` (ESP-IDF v5.5.4):

| Profile | `hq_platform.bin` | Purpose |
| ------- | ----------------- | ------- |
| `esp_core_only` | **229 664 B** (224.3 KiB) | core-only reference image |
| `esp` | 990 736 B (967.6 KiB) | full ESP image without provisioning |
| `esp_provisioning` | 990 768 B (967.6 KiB) | full ESP image with provisioning |
| `smart_home_wifi` | **990 768 B** (967.6 KiB) | smart-home product image (ThingsBoard) |
| `smart_home_ha_esp` | 977 280 B (954.4 KiB) | smart-home product image (Home Assistant) |

The size report required by the M6 quality gate compares the core-only image
with the smart-home Wi-Fi image: `smart_home_wifi - esp_core_only =
761 104 B` (743.3 KiB, 4.31x). `scripts/image_size_report.sh` prints the
table and the delta from the build directories left by the gate.

The escape-room ESP projects (`examples/escape_room/esp/`) are not built by the
gate. `idf.py size` totals on `esp32` (ESP-IDF v5.5.4), static DRAM out of
180 736 B:

| Project | Total image size | Static DRAM | Purpose |
| ------- | ---------------- | ----------- | ------- |
| `node` | 347 449 B (339.3 KiB) | 26 708 B | CAN node |
| `mqtt_node` | 1 058 637 B (1033.8 KiB) | 163 840 B | Wi-Fi/MQTT node |
| `gateway` | 1 103 369 B (1077.5 KiB) | 178 268 B | Wi-Fi/CAN gateway |

The `gateway` image also links for `esp32s3` (1 093 761 B). Its static DRAM on
`esp32` leaves 2 468 B of the static segment, so a new static buffer can stop
the link. To fit, the two Wi-Fi profiles lower `MQTT_APP_MESSAGE_MAX_LEN` to
1536 and `MQTT_CERT_MAX_SIZE` to 2560, and the gateway keeps 8 commands for
idempotency (`HQ_NODERED_COMMAND_WINDOW`). The node table is bounded by
`HQ_CAN_GATEWAY_MAX_NODES` and each child state document by
`HQ_CAN_GATEWAY_CHILD_STATE_MAX`.

A CAN node that gets no slot, or whose child the integration refuses, holds no
slot and no command queue. The gateway logs it once and lists it in
`rejected_nodes` of its state document (added through
`hq_entity_mqtt_set_state_members()`). It takes a free slot, or the slot of a
node whose heartbeat timed out, which is then listed instead; a refused child is
tried again every 5 s. `oversize_state_nodes` counts the nodes that had a child
state document dropped as too large.
