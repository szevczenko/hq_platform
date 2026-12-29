# Escape room — POC architecture

Status: proposal of 2026-12-18. The firmware side is implemented; the Node-RED
package (§7, §8) is not. This document fixes the shape of
the proof of concept for the escape-room product family, says what belongs in
`hq_platform` and what belongs in a product repository, and lists the work
packages in the format of `docs/ARCHITECTURE_BACKLOG.md` §2.4. Decisions marked
**(owner)** were taken by the owner on 2026-12-18; decisions marked
**(proposed)** are the architect's and are open to change before work starts.

## 1. Scope

### 1.1 What the POC proves

One room, driven end to end:

1. Devices appear in Node-RED without anyone typing their description.
2. The operator accepts a device and gives it a role.
3. A scenario built from generic nodes reads events and sends commands.
4. Losing the game controller puts every actuator into its configured
   fail-safe state.
5. The same device code runs behind the gateway on CAN and directly on Wi-Fi.
6. A product repository builds its firmware from `hq_platform` as a submodule
   without editing the platform.

### 1.2 Hardware in the POC (owner)

| Item | Decision |
| --- | --- |
| Gateway MCU | ESP32 or ESP32-S3 |
| Node MCU | ESP32, ESP32-S3 or ESP32-C6 |
| Gateway uplink | MQTT only. Wi-Fi or Ethernet, chosen in the defconfig; the POC uses Wi-Fi |
| Node transport | CAN (behind the gateway) or Wi-Fi (MQTT directly), chosen in the defconfig |
| Functions | RFID reader (RC522, Iduino ME138), lock, contact (reed switch), light |
| Inputs and outputs | The firmware exposes generic inputs and outputs. The operator says what an output drives (lock, light, other) |
| Devices | A device carries several functions. The gateway may carry functions too |
| Screens | The `screen_*` channels stay in the contract and are not part of the POC |

Reference firmware variants of the first product:

| Variant | Functions |
| --- | --- |
| RFID node | 1 RFID reader |
| Multi I/O node | 4 outputs and 4 inputs |
| Gateway | CAN master and MQTT uplink, plus 1 RFID reader, 2 inputs, 2 outputs |

### 1.3 Out of the POC

Gateway continuing the game without Node-RED, Ethernet backend, TLS and
per-device certificates, OTA, CANopen LSS, SQLite registry, more than one room,
screens, checkpoints that survive a Node-RED restart. Section 9 says where each
one plugs in later.

## 2. What exists and what is missing

Existing building blocks the POC reuses unchanged:

- `hq_can`, `hq_canopen` (CANopenNode), `hq_liveness`, `hq_input`, HAL GPIO,
  PWM and CAN (TWAI through `esp_twai`).
- The `hq/v1` MQTT contract: `meta` and `availability` are retained,
  `availability` has a broker last will, commands have a result topic.
- `hq_integration.h`: one transport-neutral API for the application, with child
  devices for a gateway. The Node-RED column of its mapping table is already
  written; no component implements it.
- Device contracts in YAML, the generator, and a generator that accepts a
  contract from outside the repository.
- `HQ_PRODUCT_DIR`: product Kconfig, product components, product `layers.yml`.

Gaps that block the POC:

| # | Gap | Where it shows |
| --- | --- | --- |
| G1 | A CAN node is `puzzle/node<N>` of the gateway, not a device: no `meta`, no availability, no command result | `examples/escape_room/README.md` finding 5 |
| G2 | `mqtt_app_post_data()` cannot retain | finding 1 |
| G3 | `mqtt_app_subscribe()` cannot be called from the connect callback; 10 subscriptions in all | finding 2, F-22 |
| G4 | `command_id` and `expires_at` are ignored; no wall clock | finding 4 |
| G5 | `hq_integration` has no call to publish an event | `hq_integration.h` |
| G6 | Commands are device-wide in the device contract; a device with four locks cannot address one | `docs/CONTRACTS.md` §3.2 |
| G7 | `meta_payload` lists command names only | `contracts/mqtt.asyncapi.yaml` |
| G8 | The CANopen object dictionary is written by hand and is puzzle-specific | F-13 |
| G9 | Gateway and node logic lives in `examples/escape_room`; a product cannot depend on it | — |
| G10 | No ESP-IDF project for node and gateway; only `esp32` is built | F-12 |
| G11 | Nothing on the Node-RED side | F-03 |

## 3. System

```text
              operator                    scenario author
                 │                              │
        ┌────────▼──────────────────────────────▼────────┐
        │ Node-RED                                        │
        │  hq package: registry, generic nodes, game node │
        │  product: flows, dashboard, role bindings       │
        └────────────────────┬───────────────────────────┘
                             │ MQTT hq/v1 (Mosquitto, local)
          ┌──────────────────┼─────────────────────┐
          │                  │                     │
   ┌──────▼───────┐   ┌──────▼───────┐      ┌──────▼───────┐
   │ Gateway      │   │ Wi-Fi node   │      │ POSIX node / │
   │ own functions│   │ functions    │      │ gateway      │
   │ CANopen NMT  │   └──────────────┘      │ (simulator)  │
   └──────┬───────┘                         └──────────────┘
          │ CAN, CANopen
   ┌──────▼───────┐  ┌──────────────┐
   │ CAN node     │  │ CAN node     │
   │ functions    │  │ functions    │
   └──────────────┘  └──────────────┘
```

Responsibilities:

| Layer | Owns | Never owns |
| --- | --- | --- |
| Node (CAN or Wi-Fi) | Reading inputs, driving outputs, debounce and timing, the fail-safe state of each actuator, detecting the loss of the game controller | Which input opens which lock |
| Gateway | CAN bus management, publishing each CAN node as a device, forwarding the game-controller heartbeat, its own functions | Game logic (in the POC) |
| Node-RED | Scenario, coordination, registry, operator panel, event log, game-controller heartbeat | Anything time-critical or safety-related |

The platform is not a functional-safety element (`docs/ARCHITECTURE.md` §1). An
emergency exit that works without power and without software is a hardware
requirement of every product and is outside this architecture.

## 4. Device model

### 4.1 Function = entity (proposed)

A function of a device is an *entity* of the device contract. Devices are
compositions of a small set of *entity types*; the entity type, not the device
model, defines the state, the events and the commands.

| Entity type | State | Events | Commands | Parameters (stored on the device) |
| --- | --- | --- | --- | --- |
| `input` | `active: bool` | `activated`, `deactivated` | — | `invert`, `debounce_ms` |
| `output` | `on: bool`, `level: uint` | — | `set(on, level)`, `pulse(ms)` | `invert`, `failsafe`: `off`, `on` or `hold` |
| `rfid_reader` | `present: bool`, `uid: string` | `tag_detected(uid)`, `tag_removed` | — | — |
| `puzzle` | as `hq_puzzle` today | as today | `start`, `stop`, `reset`, `solve` | as today |

The firmware does not know whether an output drives a lock or a light
**(owner)**. The operator assigns a *function* to each input and output when
accepting the device, and that assignment has two halves:

- **In Node-RED**: the function (`lock`, `light`, `contact`, or plain) is a
  label in the registry. It selects how the generic nodes present the entity:
  a `lock` shows `unlock` and `lock` and maps them to `set`; a `contact` shows
  `opened` and `closed`. The catalogue carries these presentation profiles;
  adding one is data.
- **On the device**: only what must hold without Node-RED, the `failsafe` and
  `invert` parameters. Choosing "lock, fail-safe" in the registry writes
  `failsafe` to the device, which stores it. The default before any
  configuration is `failsafe: off` (output de-energised).

`meta` therefore never changes at run time, and one firmware variant serves
every installation of its board.

The reader reports a tag; whether the tag is the right one is decided in the
scenario **(owner)**. Nodes have no local reactions in the POC **(owner)**.
`puzzle` stays available for a product that wants a self-contained puzzle with
local solve logic; the POC does not need it.

Consequences for the contract format (work package ER-02):

- `contracts/entities/<type>.yaml` defines an entity type once. The platform
  ships the four types above; a product adds its own next to its devices.
- `contracts/devices/<id>.yaml` lists entity *instances* (`id: out1`,
  `type: output`) and the device parameters. `schema_version` becomes 2.
- Parameters belong to an entity type as well as to the device. They are
  written with the device-wide command `configure` (`entity`, `id`, `value`),
  validated against the contract, stored through `hq_storage`, and reported
  in the state document. On CAN the write is an SDO; the application stores
  the value itself because CANopen object storage is off (F-13).
- A command belongs to an entity. On the wire it uses the existing channel
  with the name `<entity>.<command>`: `hq/v1/<site>/<device>/cmd/out1.set`.
  Device-wide commands (`configure`, `reboot`, `identify`) keep a plain name. The
  alternative, a new channel `.../<entity>/cmd/<name>`, changes the core topic
  set of contract v1 and every existing adapter, and buys nothing.
- An event carries `data` (`uid` for `tag_detected`); the payload schema
  already allows it.

### 4.2 Identity

| Field | Source |
| --- | --- |
| `device_id` | Wi-Fi node and gateway on ESP: `<prefix>-<12 hex digits of the base MAC>`. CAN node: `<prefix>-<8 hex digits of the serial number>`, built by the gateway from the CANopen identity object `0x1018`; the ESP node takes the serial from the low four octets of its base MAC |
| `device_type` | The device contract identifier |
| `contract_rev` | Hash of the device contract and its entity types, generated at build time |
| `fw_version` | `hq_device_info` |
| Role (`door_1`, `altar_reader`) | Given by the operator in Node-RED; never known to the firmware |

Scenarios refer to roles. Replacing a broken module means binding the role to
the new `device_id`; no flow changes.

### 4.3 Self-description

`meta` (retained) carries the identity above and the list of entity instances
with their types. Node-RED holds a *catalogue* of entity types: JSON generated
by `tools/codegen` from the same YAML. A new device built from known entity
types needs nothing on the Node-RED side. A new entity type needs one catalogue
file, loaded without a restart.

Rejected alternative: every device publishes the full schema of every entity.
A CAN node cannot do that cheaply, the gateway would need the catalogue anyway,
and the documents repeat per device what is constant per type.

## 5. Protocol

### 5.1 Discovery (no request, no broadcast)

```text
device            broker                      Node-RED
  │ CONNECT (will: availability=offline, retained)
  ├──────────────►│
  │ meta (retained)            ├─────────────►│ unknown device_id → "discovered"
  │ availability=online (ret.) ├─────────────►│ online
  │ state (retained)           ├─────────────►│
  │                            │              │ operator accepts, gives a role
  │                            │              │ → registry entry
  │ power loss                 │              │
  │               │ will: availability=offline ─►│ offline, role kept
```

- Node-RED subscribes to `hq/v1/<site>/+/meta`, `.../availability`,
  `.../state`, `.../event`, `.../cmd/+/res`.
- Node-RED restart: the retained messages rebuild the live view; the registry
  file gives the accepted devices and roles.
- Broker restart without persistence: every device republishes `meta`,
  `availability` and `state` on reconnect. This is already the rule for
  `availability` (`docs/CONTRACTS.md` §4.3.4) and becomes the rule for all
  three.
- A changed `contract_rev` or `fw_version` on a known `device_id` marks the
  registry entry "changed" for the operator instead of replacing it silently.
- A device removed by the operator: Node-RED clears its retained topics with
  empty retained payloads.

For a CAN node the gateway does all of this on the node's behalf through
`hq_integration_add_child()` and `hq_integration_set_child_online()`. From the
broker's side a CAN node and a Wi-Fi node look the same, except that the meta
of a child names its gateway (`via`).

### 5.2 Topics

All devices use the device channels of contract v1. `room_id` appears only in
the game-controller heartbeat.

| Topic | Direction | Retained |
| --- | --- | --- |
| `hq/v1/<site>/<device>/meta` | device → | yes |
| `hq/v1/<site>/<device>/availability` | device, broker will → | yes |
| `hq/v1/<site>/<device>/state` | device → | yes |
| `hq/v1/<site>/<device>/event` | device → | no |
| `hq/v1/<site>/<device>/cmd/<entity>.<command>` | → device | no |
| `hq/v1/<site>/<device>/cmd/<entity>.<command>/res` | device → | no |
| `hq/v1/<site>/<device>/health` | device → | no |
| `hq/v1/<site>/<room>/gm/heartbeat` | Node-RED → | no |

The `puzzle_*` channels (`.../<room>/<device>/puzzle/<id>/...`) were superseded
by child devices and removed with contract 3.0.0.

`state` is one retained document per device with an object per entity, because
a retained topic holds one message.

### 5.3 Commands

- Node-RED sets `command_id` (idempotency key), `corr_id` and `expires_at`.
- The device keeps the last N `command_id` values and answers a duplicate with
  the stored result without executing it again.
- Every command gets a result on `/res` with `corr_id`, `ok`, `code`, also an
  unknown command and a command that is never completed (`timeout`). `code` is
  always a string; the list is in `docs/CONTRACTS.md` §4.3.
- Every device has the implicit commands `configure`, `game` (`active: bool`)
  and `reset`. The game is active only after `game {active: true}`; a heartbeat
  alone never makes it active.
- While the fail-safe latch is set, `set` and `pulse` are rejected with code
  `failsafe`. `configure` stays allowed, and a changed `failsafe` parameter is
  applied at once.
- The command node in Node-RED has a timeout; no result within it is an error
  output, not a silent drop.
- Wall clock: the device takes the time from `ts` of the game-controller
  heartbeat. Before the first heartbeat `expires_at` is not checked. No NTP
  server is needed on the local network.

On CAN a command is an SDO write; commands are not mapped to RPDOs. The node
validates it in the write, and the gateway produces the `/res` message from the
SDO response: success means that the node accepted the command. A node that is
not NMT operational aborts with `0x08000021` (reported as `sdo_abort`), and the
fail-safe latch with `0x08000022` (reported as `failsafe`).

### 5.4 Liveness and fail-safe

```text
Node-RED game node ──gm/heartbeat (MQTT, 1 s)──► gateway ──CAN heartbeat (200 ms)──► CAN nodes
                   └────────────────────────────► Wi-Fi nodes (subscribe directly)
```

- Every node has one application watchdog (`hq_liveness`) on the heartbeat it
  receives. It counts only while the game is active: a node that boots before
  the controller unlocks nothing.
- On timeout every output goes to its stored `failsafe` parameter, the state
  carries the `failsafe` flag and the game stays active.
- Fail-safe is a latch. It is cleared by `reset`, or by a heartbeat that returns
  while the game is active. Clearing it moves no output and does not change the
  game-active flag. After a `reset` with no heartbeat the latch is set again.
  The rule is the same on CAN and on MQTT.
- POC behaviour: losing Node-RED stops the game on every node. The gateway
  forwards the CAN heartbeat only while the controller heartbeat is younger
  than `gm_timeout_ms` (default 3000), so the CAN nodes time out too.
- Later: the gateway keeps the game alive (`gm_timeout_ms = 0` plus a scenario
  it can run). Nothing in the node changes. `0` can already be chosen: the
  gateway then always sends the CAN heartbeat.

### 5.5 Security in the POC

- Mosquitto on the local network, no anonymous access, one user per device,
  ACL limited to `hq/v1/<site>/<device_id>/#` plus read access to the
  heartbeat. Gateway: its own prefix and those of its children.
- A device that is not accepted by the operator is visible and unusable: the
  generic nodes address roles, and a role exists only for an accepted device.
- Payloads are validated against the contract on both sides; an unknown `v` is
  rejected.
- TLS, per-device certificates and secure boot exist in the platform
  (`docs/SECURE_BOOT_AND_OTA_ARCHITECTURE.md`) and are switched on after the
  POC.

## 6. Firmware architecture

### 6.1 Components

```text
product application (thin main per firmware variant)
        │
        ▼
hq_entity            domain       typed entity table built from the contract;
                                  state, events, command dispatch, fail-safe hook
hq_entity_blocks     domain       input, output, rfid_reader blocks over the io interfaces
hq_output, hq_input  io           output and debounced input on HAL GPIO/PWM
        │
        ├── Wi-Fi node / gateway ──► hq_entity_mqtt   integrations   entity table ⇄ JSON over hq_integration
        │                             hq_nodered       integrations   hq_integration for hq/v1 (HQ_INTEGRATION_NODERED)
        │
        └── CAN node ─────────────► hq_entity_canopen integrations   entity table ⇄ object dictionary
                                     hq_canopen, hq_can

gateway only:  hq_can_gateway  integrations   NMT master, node discovery by 0x1018,
                                              remote entities → hq_integration children,
                                              heartbeat forwarding
```

Names are proposals; ER-04 fixes them. The point of the split is that a
function block (`output`) is written once against `hq_entity` and never sees JSON
or CAN.

Layer check against `tools/layers.yml`: `hq_entity` uses core and io only
(domain rule). The three adapters use domain, connectivity and fieldbus, which
the integrations layer allows. An image links `hq_entity_mqtt` or
`hq_entity_canopen`; the gateway links `hq_entity_mqtt` for its own functions
and `hq_can_gateway` for the bus.

`hq_puzzle` is unchanged. A `puzzle` entity is a block that wraps it.

### 6.2 One configuration switch for the transport

No role symbol is added: the enabled components say what the image is.

| Enabled in the defconfig | Image |
| --- | --- |
| `HQ_ENTITY_CANOPEN` | CAN node |
| `HQ_ENTITY_MQTT` + `HQ_NODERED` | Wi-Fi node |
| `HQ_ENTITY_MQTT` + `HQ_NODERED` + `HQ_CAN_GATEWAY` | Gateway (with its own functions) |
| `HQ_NET_WIFI` or `HQ_NET_ETH` | Uplink of a Wi-Fi node or gateway (existing symbols) |

`HQ_NET_ETH` remains a skeleton in the POC; note for the later backend that
ESP32 has an internal EMAC and ESP32-S3 needs an SPI Ethernet chip, so the
backend must cover both.

### 6.3 CANopen mapping

The details are in `docs/CAN.md`.

- The generator writes the object dictionary from the device contract; the
  optional `canopen` section is described in `docs/CONTRACTS.md` §3.7.
- Entity state maps to TPDOs sent on change and on an event timer. Commands and
  parameters are SDO only, one object per command and per parameter.
- Events are queued in an event FIFO at `0x2004`. A TPDO carries the newest
  `seq` and the count of lost events; the gateway reads the records by SDO and
  acknowledges each. The node boot id is at `0x2004:9`, the gateway puts
  `event_id` into the event `data`, and lost events show in the child state as
  `"events_lost": {"count": n}`.
- `rfid_reader.uid`: a length byte and up to 7 raw bytes in a TPDO of its own,
  lowercase hex on MQTT. That covers the 4-byte and 7-byte identifiers of the
  cards an RC522 reads; 10-byte identifiers are refused on CAN and are a
  documented limit.
- Identity object `0x1018`: vendor, product code = first 8 hex digits of SHA-256
  of the contract id, revision = `contract_rev`, serial = MAC-derived on ESP.
  The gateway reads it by SDO and knows from its compiled-in table of device
  contracts how to decode the node. A node with an unknown product code is
  published with `meta` only, flagged `unsupported`; a known product code with
  another revision is flagged `revision_mismatch`.
- The node id is set at run time and is never generated into the object
  dictionary: NVS (console command `node-id`, default `ER_NODE_ID` of Kconfig)
  on ESP, the `ER_NODE_ID` environment variable on POSIX. The gateway serves
  ids 1..31. LSS stays in F-13.

### 6.4 Targets

`scripts/check_profiles.sh` builds for one `IDF_TARGET` (default `esp32`). The
POC needs a target per profile: `esp32`, `esp32s3` and `esp32c6` for the node,
`esp32` and `esp32s3` for the gateway. ESP32-C6 is the first RISC-V target of
the platform; expect work in the build scripts and the `sdkconfig` defaults,
not in the components.

## 7. Node-RED package

Lives in `nodered/` of this repository during the POC **(owner)** and moves to
its own repository at the first release (ER-12).

### 7.1 Why generic nodes

A node type in the Node-RED palette is registered when its module is loaded.
Device functions therefore do not become palette entries. Three generic nodes
are configured from the registry instead: the edit dialog asks the runtime
(HTTP admin endpoint) for the accepted roles, then for the entities of the
chosen role, then shows the events or commands of that entity (through the
presentation profile of its function, §4.1) with a parameter form built from
the catalogue. Adding a device changes data, not
code, so nothing restarts. To be confirmed by the ER-08 prototype before the
rest is built on it.

Not used: flows generated through the Admin API (a deploy under the author's
hands, and merge conflicts with an open editor) and one subflow per device
(drifts from the contract).

### 7.2 Parts

| Part | Kind | Purpose |
| --- | --- | --- |
| `hq-site` | config node | Broker connection, `site_id`, `room_id`; owns the registry and the catalogue |
| `hq-event` | node, output | Emits an event of role + entity (`altar_reader.rfid.tag_detected`) |
| `hq-state` | node, output or query | Emits state changes; answers the current value |
| `hq-command` | node, input, two outputs | Sends a command, waits for the result; outputs done / failed |
| `hq-game` | node | Game state machine and heartbeat (§8) |
| Devices tab | editor sidebar | Discovered and accepted devices: accept, role, function and fail-safe of each input and output, remove, "changed" warning |
| Admin endpoints | HTTP | `/hq/devices`, `/hq/roles`, `/hq/catalog` for the dialogs and the tab |

### 7.3 Registry

A JSON file in the Node-RED user directory, written atomically by `hq-site`.

| View | Where it comes from |
| --- | --- |
| Discovered | Retained `meta` on the broker with no registry entry |
| Accepted | Registry entry: `device_id`, role, `device_type`, `contract_rev`, `fw_version`, accepted at; per entity: name, function, the parameters written to the device |
| Available | `availability` right now; never stored |
| Last contact | Updated in memory, flushed periodically |

The registry is the source of truth for the entity parameters: when a device
comes online and its reported parameters differ (a replaced module, a factory
reset), `hq-site` writes them again and logs it.

The brief distinguished "accepted" from "registered"; here they are one state.
SQLite is justified when the event history has to be queried; the POC logs
events to a file.

### 7.4 Operator panel

Device management is the sidebar tab in the POC. Game control and status use
Node-RED Dashboard 2.0 (`@flowfuse/node-red-dashboard`) in the product flows:
start, stop, reset, timer, device status, last events. The dashboard is product
content; the package supplies the data.

## 8. Game logic in the POC

- `hq-game` holds the state `idle → running ⇄ paused → finished | aborted`,
  the game timer, and sends the heartbeat while the game is running or paused.
- Commands in: `start`, `pause`, `resume`, `stop`, `reset`. `reset` fans out
  to every accepted device.
- Outputs: state changes and timer ticks, so flows react to "game started".
- A scenario is one flow tab bound to one `hq-site`. Several scenarios are
  several tabs; only the scenario selected in `hq-game` receives events.
- Puzzle dependencies are wires and `hq-state` checks in the POC. A dedicated
  puzzle-graph node, checkpoints and persistence of the game state are later
  work; the game node keeps its state in one object so that persisting it is an
  addition.

## 9. Repositories

Rule: the platform knows entity types and transports. It does not know a room,
a board or a customer.

### 9.1 `hq_platform`

| Path | Content |
| --- | --- |
| `src/domain/hq_entity` | Entity runtime |
| `src/domain/hq_entity_blocks` | `input`, `output`, `rfid_reader` blocks |
| `src/io/hq_output`, `src/io/hq_input` | Output and debounced input on the HAL |
| `src/integrations/hq_nodered` | `hq_integration` for `hq/v1` |
| `src/integrations/hq_entity_mqtt`, `hq_entity_canopen`, `hq_can_gateway` | Adapters and the gateway |
| `contracts/entities/` | The base entity types and the presentation profiles (`lock`, `light`, `contact`) |
| `contracts/devices/` | Reference devices only |
| `contracts/mqtt.asyncapi.yaml` | The wire contract |
| `tools/codegen` | C headers, object dictionary, Node-RED catalogue |
| `nodered/` | The generic package (until ER-12) |
| `examples/escape_room` | Thin reference node and gateway, POSIX and ESP; the simulator |
| `tests/` | Host tests, contract tests, end-to-end test with broker and Node-RED |

### 9.2 Product repository

One repository per finished product **(owner)**: the firmware variants built
for its dedicated hardware.

```text
<product>/
├─ hq_platform/                submodule, pinned to a release tag
├─ Kconfig                     product symbols (HQ_PRODUCT_DIR)
├─ CMakeLists.txt              product components for the host build
├─ layers.yml                  product layer for check_deps.py
├─ contracts/
│  ├─ entities/                product entity types, if any
│  └─ devices/                 rfid_node.yaml, multi_io.yaml, gateway.yaml
├─ components/                 drivers and blocks the platform does not have
│                              (RFID reader chip), each with a host mock
├─ boards/<board>/             pin map, sdkconfig defaults, partition table
├─ firmware/
│  ├─ rfid_node/               ESP-IDF project + defconfig per target/transport
│  ├─ multi_io/
│  └─ gateway/
├─ nodered/                    flows, dashboard, settings, package.json that
│                              pins the hq package version
├─ deploy/                     Mosquitto and Node-RED (compose, users, ACL)
└─ tests/                      host build of every variant, scenario smoke test
```

What the product never does: edit a file under `hq_platform/`, copy code from
`examples/`, define a topic.

The RC522 (Iduino ME138 module) is an SPI device and the HAL has no SPI. The
platform provides an `rfid_reader` block over an injected polling driver; the
product component implements that driver with the ESP-IDF SPI master directly
and supplies a host fake. The platform contains no chip-specific RFID driver.
A HAL bus interface is a later platform package, decided when a second product
needs it.

### 9.3 What the submodule model needs from the platform

- G9: gateway and node logic as components.
- Release tags and a compatibility statement: platform tag ↔ contract version
  (`hq/v1`, device `schema_version`) ↔ Node-RED package version.
- A product template (`examples/product_template`) that the test suite builds,
  extending `tests/tools/test_product_extension.py`.
- Platform submodules are nested (mbedtls, mongoose, CANopenNode, …): document
  `git submodule update --init --recursive` and the checkout size.

## 10. Confirmed decisions and remaining assumptions

Confirmed by the owner on 2026-12-18:

| Id | Decision |
| --- | --- |
| D1 | Tag validation is in the scenario; the node reports the identifier |
| D2 | Inputs and outputs are generic in the firmware; the operator defines what an output is (§4.1) |
| D3 | No node-local reactions in the POC |
| D4 | RFID reader: RC522, Iduino ME138 module |
| D5 | The integration is named `hq_nodered` (`HQ_INTEGRATION_NODERED`) |

Decisions of the review of 2026-12-28 (R1–R4 confirmed by the owner, R1 as
amended by the owner; R5–R8 proposed by the architect), all implemented:

| Id | Decision |
| --- | --- |
| R1 | Fail-safe is a latch. It is cleared by the device command `reset`, or by the application watchdog when the controller heartbeat returns while the game is still active. Clearing the latch moves no output and does not change the game-active flag. Same rule on CAN and on MQTT |
| R2 | While the latch is set, commands that drive an output (`set`, `pulse`) are rejected with code `failsafe`. `configure` stays allowed and a changed `failsafe` parameter is applied immediately |
| R3 | `game` (`active: bool`) and `reset` are implicit device-level commands of every device, like `configure`. The game is active only after `game {active:true}`; a heartbeat alone never makes it active |
| R4 | CANopen identity: product code = first 8 hex digits of SHA-256 of the contract id, revision = `contract_rev` |
| R5 | The node id of a CAN node is set at run time (stored value, Kconfig default), never generated into the object dictionary |
| R6 | The RFID uid travels on CAN as raw bytes (length + up to 7 bytes) and as a lowercase hex string on MQTT |
| R7 | Every command gets a result on `/res`, including unknown commands and commands that never complete. `code` is always a string |
| R8 | The gateway forwards the CAN game-master heartbeat only while the controller heartbeat is fresh, by default (3000 ms). `0` stays available as an explicit choice |

Still an assumption:

| Id | Assumption | Effect if wrong |
| --- | --- | --- |
| A1 | At most 8 CAN nodes per gateway in the POC (`HQ_INTEGRATION_CHILDREN_MAX`, `HQ_CAN_GATEWAY_MAX_NODES`) | Raise both bounds and the subscription model (G3) |
| A2 | An output is on/off with an optional PWM level; no other output kinds (servo, addressable LED) in the POC | A new entity type per kind |

## 11. Work packages

Format and rules: `docs/ARCHITECTURE_BACKLOG.md` §2. The implementer tasks of
every package are in `TASKS.md` at the repository root.

```text
ER-01 ─► ER-03 ─┐
ER-02 ─► ER-04 ─┼─► ER-06 ─► ER-07 ─► ER-11
        ER-05 ──┘
ER-02 ─► ER-08 ─► ER-09 ─► ER-10 (needs ER-06)
ER-12 last
```

### ER-01 MQTT client: retain, subscribe on connect, subscription count

Closes G2, G3. Add a retain flag to the publish path; make subscribing from the
connect callback work or give the client a list of subscriptions it restores on
every connect; decide wildcard subscription for children against raising
`MAX_SUBSCRIPTIONS`. Read: `src/connectivity/hq_mqtt`, findings 1–3 of
`examples/escape_room/README.md`, F-22.

### ER-02 Contract v2: entity types, entity commands, catalogue

Closes G6, G7. `contracts/entities/`, entity parameters and the `configure`
command, presentation profiles, device schema version 2, the `canopen`
section, `meta_payload` with identity and entity instances, the state document
shape (§5.2 open point), the generator output for the Node-RED catalogue.
Migrate `puzzle_rfid.yaml` and `rgb_lamp.yaml`; keep the Home Assistant entity
table working. Read: `docs/CONTRACTS.md`, `tools/codegen`,
`tests/tools/test_codegen.py`.

### ER-03 `hq_nodered`: the `hq/v1` integration

Closes G4, G5 and the reserved Kconfig slot. Implements `hq_integration`
including children; adds `hq_integration_publish_event()` and the child
variant; `meta`, availability with will, health, command results, the
`command_id` window, time from the heartbeat. Home Assistant and ThingsBoard
get the new call or return `UNSUPPORTED`. Read: `hq_integration.h`,
`src/integrations/hq_homeassistant` (closest existing adapter).

### ER-04 `hq_entity` and the base blocks

The entity runtime of §6.1 with the fail-safe hook to `hq_liveness` and stored
entity parameters; `input`, `output`; `hq_entity_mqtt`. Decide the names, the bounds (entities per
device, fields per entity) and the thread model (finding 7: one stepping task).
Fix finding 8 (debounce) in the `input` block.

### ER-05 CANopen mapping from the contract

Closes G8 and the first item of F-13. Object dictionary generation,
`hq_entity_canopen`, identity object, the 7-byte limit for `uid`. The
restriction "one CANopenNode instance per process" stays.

### ER-06 `hq_can_gateway`

Closes G1, G9. Moves the bridge out of `examples/escape_room`, generalises it
from the puzzle status to entities, reads `0x1018`, publishes children, forwards
the heartbeat, hosts the gateway's own entities. The example shrinks to a thin
main. The existing `escape_room_tests` cases are ported, not deleted.

### ER-07 ESP builds and the product hook

Builds on the delivered F-32 product hook. Closes G10: F-12, a target per profile
in `check_profiles.sh`, profiles for CAN node, Wi-Fi node and gateway, bench run
with the `esp32-can-bench` set-up. Ethernet stays a skeleton.

### ER-08 Node-RED package: registry and generic nodes

First step is the prototype of §7.1 (one `hq-command` node whose dialog is
filled from an admin endpoint) with the result recorded. Then `hq-site`, the
registry (including functions and the parameter write-back of §7.3), the
catalogue loader, the sidebar tab, `hq-event`, `hq-state`,
`hq-command`. Tests with the Node-RED test helper and a broker.

### ER-09 Game node and reference scenario

`hq-game` (§8) and a reference flow: tag on the reader → unlock → light, with
start, stop and reset from a dashboard.

### ER-10 Simulator and end-to-end test

POSIX gateway and nodes on `vcan`, Mosquitto and Node-RED in containers, one
scripted run of the reference scenario and one run that kills Node-RED and
checks the fail-safe. Extends `scripts/validate_broker_integration_tests.sh`.

### ER-11 Product template and first product

`examples/product_template` built by the test suite; then the first product
repository with the three variants of §1.2 on its hardware.

### ER-12 Release

Tags, the compatibility statement of §9.3, moving `nodered/` to its own
repository with the catalogue published as a build artefact of the platform.

## 12. After the POC

| Topic | Where it plugs in |
| --- | --- |
| Gateway continues the game | `hq_can_gateway` with `gm_timeout_ms = 0` and a scenario format it can execute; needs its own design |
| Ethernet uplink | `HQ_NET_ETH` backend (F-03), finding 3 |
| TLS, per-device credentials, provisioning | `hq_mqtt` verified TLS, `hq_wifi_provisioning`; broker ACL from the registry |
| OTA | Wi-Fi nodes and gateway: `hq_ota_http`; CAN nodes: `hq_update_can` |
| Node id assignment | CANopen LSS (F-13) |
| Screens | The existing `screen_*` channels |
| Several rooms | `room_id` per `hq-site`; one broker, one Node-RED or one per room |
| Registry in SQLite, event history | Behind the admin endpoints of `hq-site` |
| Lifecycle of a CAN device | ARCH-30 |
