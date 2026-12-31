# Escape-room entity reference

This example connects contract-generated entity devices over CANopen and MQTT.
It has three POSIX applications built from the same `er_device` runtime:

| Application | Profile | Role |
| --- | --- | --- |
| `escape_room_node` | `defconfig/escape_room_node.defconfig` | Four outputs and four inputs on a generated CANopen object dictionary; no MQTT or gateway component. |
| `escape_room_mqtt_node` | `defconfig/escape_room_node_mqtt.defconfig` | The same entity contract and HAL channels directly on MQTT. |
| `escape_room_gateway` | `defconfig/escape_room_gateway.defconfig` | Its own RFID/input/output entities on MQTT plus discovered CANopen nodes published as child devices. |

`er_device.c` attaches the generated entity table to the HAL input/output blocks,
runs the selected integration adapter, and supervises the game-controller
heartbeat with `hq_liveness`. The CAN variant links `hq_entity_canopen`,
CANopenNode, and an object dictionary generated from `er_multi_io.yaml`. The MQTT
variant links `hq_entity_mqtt` instead. There is no hand-written object dictionary
or application-specific status/command PDO.

## Generated CANopen interface

The build generates both sides of the wire contract:

- `hq_contract_er_multi_io_canopen.h` and `canopen_er_multi_io/OD.c/.h` describe
  the node identity, object indices, TPDOs, events, commands, and parameters.
- `hq_can_gateway_table.h` describes the same devices to `hq_can_gateway`, which
  uses it to identify children, read initial state over SDO, decode TPDOs and
  events, and encode command/parameter SDO transfers.

The standard CANopen frames remain NMT (`0x000`), node boot-up/heartbeat
(`0x700 + node_id`), and SDO request/response (`0x600`/`0x580 + node_id`). The
game-master heartbeat is the operational heartbeat of node 100 (`0x764`). Entity
state TPDO and event FIFO TPDO COB-IDs come from the generated tables; do not duplicate
them in application code.

Application objects are organized by purpose: liveness timeout `0x2000`, game
active `0x2001`, fail-safe `0x2002`, entity state from `0x2100`, commands from
`0x2200`, parameters from `0x2300`, and the event FIFO at `0x2004`. Identity is
read from `0x1018`, subindices 1–4. A node starts pre-operational; the gateway
sends NMT start when it announces boot-up or waits in pre-operational. It reads
the identity at the first heartbeat of a node in any NMT state, so nodes that
already run when the gateway starts are found, and again at every boot-up. A
failed identification is repeated while the node is heard, after 1 s, 2 s, 4 s
and so on up to 30 s; the node keeps its slot meanwhile, until it falls silent
and another node needs the slot. Every node runs the same object dictionary; the
COB-ID bases in it get the node id added at run time. The dictionary is
process-wide, so a process runs one CANopen node.

The gateway serves node ids 1..31 and at most 8 nodes. A node without a slot is
listed in `rejected_nodes` of the gateway's state; when the table is full, a
silent node gives up its slot to a waiting one.

The product code of a node is the first 8 hex digits of SHA-256 of the contract
id, and its revision is `contract_rev`. A node with a known product code but
another revision is published with `"revision_mismatch": true` in its meta, and
its commands are answered with code `revision_mismatch`.

## MQTT entity and child-device path

Every device uses the device channels in `contracts/mqtt.asyncapi.yaml`:

```text
hq/v1/<site>/<device>/meta                 retained capabilities
hq/v1/<site>/<device>/availability         retained online/offline state
hq/v1/<site>/<device>/state                retained entity state document
hq/v1/<site>/<device>/event                discrete entity events
hq/v1/<site>/<device>/cmd/<name>           entity or device command
hq/v1/<site>/<device>/cmd/<name>/res       command result
```

A CAN node is a child device in its own right, not a subtopic of the gateway.
Its id is `<ER_NODE_PREFIX>-<serial as eight hex digits>` (default prefix
`node`). For example, serial 1 becomes `node-00000001`, with state at
`hq/v1/site1/node-00000001/state` and commands at
`hq/v1/site1/node-00000001/cmd/out1.set`. The gateway supplies the child's meta
and availability, forwards its state and events, and executes its commands over
CANopen SDO. Command results return through the same integration path.

The gateway's own `game` command updates its entity runtime and replicates the
game-active value to every identified CAN node. Entity commands such as
`out1.set` address only the selected child. Command envelopes carry `v`, `ts`,
`command_id`, `corr_id`, and `expires_at`; command parameters are in `params`.

## Heartbeat, fail-safe, and availability

- The gateway sends the CAN game-master heartbeat every 200 ms by default, and
  only while the MQTT heartbeat at `hq/v1/<site>/<room>/gm/heartbeat` is younger
  than 3000 ms (`ER_GM_TIMEOUT_MS`, on ESP
  `CONFIG_ER_GATEWAY_GM_TIMEOUT_MS`). Losing the controller therefore ends the
  game on the CAN nodes. The explicit value `0` makes the gateway the game
  master: it always sends the CAN heartbeat and logs a warning at start.
- A node supervises that heartbeat only while its game is active. An inactive
  node resets the watchdog and never times out. Loss while active enters the
  entity fail-safe state and drives outputs to their safe state; the game stays
  active and only `game` with `active: false` ends it.
- A heartbeat that returns while the game is active clears the fail-safe latch,
  on CAN and on MQTT alike; `reset` clears it on purpose. Neither moves an
  output. After a `reset` with the heartbeat still missing, the latch is set
  again one timeout later. A heartbeat never makes the game active.
- The gateway tracks each node's own CAN heartbeat separately. A silent node is
  marked offline through `hq_integration_set_child_online()`; this is independent
  of game-active and fail-safe state.
- Initial entity state is read over SDO. Later state changes arrive in generated
  TPDOs, and input/event records are decoded according to the generated gateway
  table. Failed integration publications remain pending for a later gateway
  step.

## Build and run

Configure the gateway profile (which also builds both generated node identities
and the host tests):

```bash
cmake -S . -B build_profiles/escape_room_gateway \
  -DHQ_DEFCONFIG="$PWD/defconfig/escape_room_gateway.defconfig" \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_profiles/escape_room_gateway --parallel
```

For a two-application SocketCAN run:

```bash
sudo ip link add dev vcan0 type vcan
sudo ip link set up vcan0

ER_CAN_IFACE=vcan0 ER_NODE_ID=1 ER_SERIAL_NUMBER=1 \
  build_profiles/escape_room_gateway/examples/bin/escape_room_node
ER_CAN_IFACE=vcan0 ER_MQTT_URL=mqtt://127.0.0.1:1883 \
  build_profiles/escape_room_gateway/examples/bin/escape_room_gateway
```

Use separate terminals for the node and gateway. `ER_NODE_ID` (1..127) selects the
CANopen node id of the POSIX node at run time; every node runs the same binary,
and the gateway serves only 1..31. The ESP node stores its id in NVS: set it
with the console command `node-id <1..31>` and restart (`node-id` alone shows
it; the default is `CONFIG_ER_NODE_ID`, 1). The direct MQTT application uses
`ER_DEVICE_ID` (default `multi_io1`), `ER_SITE`, `ER_ROOM`, `ER_MQTT_URL`, and
`ER_HB_TIMEOUT_MS`; it does not need SocketCAN.

Parameters set with `configure` are stored on littlefs and applied at the next
boot before any output is opened. On ESP they live on the `storage` partition.
The POSIX applications use one image file each, `ER_STORAGE_IMAGE`, by default
under `/tmp` and named after the node id or device id; delete it to return to
the contract defaults.

For example, after the gateway has discovered serial 1, this sets output 1 (use
current epoch milliseconds for `ts` and a future `expires_at`):

```bash
mosquitto_pub -t hq/v1/site1/node-00000001/cmd/out1.set -m \
  '{"v":1,"ts":1760000000000,"command_id":"cmd-1","corr_id":"corr-1","expires_at":1760000060000,"params":{"on":true,"level":80}}'
```

## ESP hardware bench

Each project under `esp/` takes its default pins from
`sdkconfig.defaults.<target>`. They avoid strapping, SPI flash, PSRAM,
USB-JTAG and console UART0 pins; check them against the board schematic.

| Signal | esp32 | esp32s3 | esp32c6 |
| --- | --- | --- | --- |
| Outputs 1, 2, 3, 4 | 13, 14, 18, 21 | 4, 5, 6, 7 | 18, 19, 20, 21 |
| Inputs 1, 2, 3, 4 | 22, 23, 25, 27 | 8, 9, 10, 11 | 0, 1, 2, 3 |
| TWAI TX, RX | 19, 4 | 17, 18 | 22, 23 |

The gateway uses outputs and inputs 1 and 2 only; esp32c6 is not one of its
supported targets. The direct Wi-Fi node does not use TWAI. The CAN projects copy the
TWAI pins of the target file into their defconfig at configure time
(`esp/target_pins.cmake`), so change them there, not with `menuconfig`. The root
project does the same for the `escape_room_{node,gateway}_esp` profiles. An
existing `sdkconfig` keeps its GPIO values; delete it to take new defaults.

`defconfig/esp_can.defconfig` (the CAN demo profile, not these projects) keeps
TWAI TX on GPIO5, which is a strapping pin on esp32, to match the bench wiring.

An existing `sdkconfig` also hides other changed defaults:

- the root project now uses `partitions.csv` (4 MB flash, two OTA slots);
  delete an existing root `sdkconfig` to pick up the new partition table;
- an existing gateway project `sdkconfig` keeps the old
  `CONFIG_ER_GATEWAY_GM_TIMEOUT_MS=0` (the gateway acts as the game master)
  until it is regenerated: delete it, or set the value in `menuconfig`.

Flashing the CAN node, direct Wi-Fi node, and gateway images, CAN wiring, broker
discovery, commands, and heartbeat loss are covered by the
[escape-room bench checklist](../../docs/tests/ESCAPE_ROOM_BENCH_CHECKLIST.md).
This is a **human follow-up and has not been run** by the automated tests.

## Tests

`escape_room_tests` runs a real generated CANopen entity node and the entity
gateway on an in-process CAN bus, with the integration stub at the MQTT boundary.
It covers all six end-to-end behaviors:

1. node state reaches the gateway and MQTT;
2. an MQTT entity command changes the node and its published state;
3. heartbeat loss while active triggers fail-safe;
4. an inactive node never times out;
5. CAN heartbeat forwarding requires a fresh game-controller heartbeat; and
6. a silent node is reported offline.

Run that test alone with:

```bash
ctest --test-dir build_profiles/escape_room_gateway -R '^escape_room_tests$' --output-on-failure
```

The neighboring `er_canopen_node_tests`, `er_gateway_child_tests`,
`er_gateway_decode_tests`, `er_device_tests`, and `er_gateway_device_tests`
cover the generated node adapter, child discovery/decoding/commands, and the
shared entity runtime. The broker integration test additionally checks retained
meta, availability, and state documents for the gateway and two CAN children
when its container and SocketCAN prerequisites are available.
