# Escape-room reference: gateway and puzzle node over CAN

Two POSIX applications that prove the platform pieces compose into the
escape-room product (ARCH-12):

- **`escape_room_node`**: one `hq_puzzle_gpio_input` puzzle supervised by the
  game-master heartbeat (`hq_liveness`), a CANopen device on CAN. No Wi-Fi,
  no MQTT.
  Profile `defconfig/escape_room_node.defconfig`.
- **`escape_room_gateway`**: tracks the nodes on CAN, sends the game-master
  heartbeat and bridges node state and commands to MQTT using the topics of
  `contracts/mqtt.asyncapi.yaml`.
  Profile `defconfig/escape_room_gateway.defconfig`.

The legacy node logic is in `escape_room_lib` (`er_node`, plus
`escape_room_canopen` = CANopenNode `CANopen.c` and `canopen/OD.c`). The gateway
and protocol live in `src/integrations/hq_can_gateway`; the two
`escape_room_*.c` files are thin POSIX mains. The MQTT side of the gateway is a
publish function plus `er_gateway_on_mqtt_message()`, so the host test runs the
whole chain without a broker.

## CANopen layout

The nodes are CANopen devices (CiA 301, CANopenNode via `hq_canopen`); the
gateway is a lightweight NMT master. Frames are classic, 11-bit, 125/250/500
kbit/s as configured on the bus. `er_proto` holds the identifiers.

| COB-ID | CANopen object | direction | data |
| --- | --- | --- | --- |
| `0x000` | NMT command | gateway to nodes | `[1 start, node_id]` |
| `0x700 + node_id` | boot-up / heartbeat | node to bus | `[NMT state]`: `0` boot-up, `0x7F` pre-operational, `5` operational |
| `0x700 + 100` | heartbeat of the game master | gateway to nodes | `[5]` (every 200 ms) |
| `0x180 + node_id` | TPDO1 (status) | node to gateway | `[state, solve_reason, attempts lo, attempts hi, flags]` = objects `0x6000`, `0x6001`, `0x6002`, `0x6003` |
| `0x200 + node_id` | RPDO1 (command) | gateway to node | `[1 start, 2 stop, 3 reset, 4 solve]` = object `0x6200` |
| `0x580/0x600 + node_id` | SDO | both | parameter access, e.g. `0x2000` liveness timeout (ms), `0x1017` heartbeat period |

The object dictionary is `canopen/OD.c` (derived from the CANopenNode DS301
example; application objects `0x2000`, `0x6000`-`0x6003`, `0x6200` and the
default PDO set added by hand). `node_id` is 1..31; ids are assigned by the
build (`ER_NODE_ID`); the node-id strategy for production (LSS or DIP switches)
is not decided. `state` and `solve_reason` are the numeric values of
`hq_puzzle_state_t` and `hq_puzzle_solve_reason_t`; `flags` bit 0: the node's
fail-safe policy has fired. A node boots pre-operational, sends its boot-up
message and a heartbeat every 500 ms, and sends no PDO until the gateway has
started it; the gateway sends NMT start whenever it sees a boot-up or a
pre-operational heartbeat. TPDO1 goes out on every change and every second
(event timer). RPDO1 is accepted only in operational.

Limits of this stage: one CANopenNode instance per process (global object
dictionary), no object storage to flash (`CO_CONFIG_STORAGE` off), no LSS and
no SYNC in use. On boot-up the gateway reads identity object `0x1018`
sub-objects 1..4 with its non-blocking SDO client. The gateway does not run a
full NMT master (no node guarding, no other SDO configuration of nodes yet).

## Behaviour

- The node counts the heartbeat **only while the puzzle is ACTIVE**. A node
  that has not been started cannot time out, and a node that boots before the
  gateway unlocks nothing. If the heartbeat is missing for
  `ER_HB_TIMEOUT_MS` (default 3000) while ACTIVE, the node calls
  `hq_puzzle_on_failsafe()`: the puzzle becomes SOLVED with reason
  `failsafe`, and the status carries the failsafe flag.
- The gateway sends the CAN heartbeat every 200 ms. With
  `ER_GM_TIMEOUT_MS=0` (default) the gateway is the game master. With a
  non-zero value it forwards the heartbeat only while the MQTT game-master
  heartbeat (`hq/v1/<site>/<room>/gm/heartbeat`) is that fresh, so losing the
  game controller (Node-RED) reaches the nodes' fail-safe.
- The node policy is `FAIL_SAFE` in the POSIX main; with `FAIL_SECURE` the puzzle stays
  ACTIVE (locked) and only the failsafe flag is reported.
- Events are retried until the broker accepts them; `event_id` carries the
  gateway start time, so it stays unique across restarts. Two state changes
  between two published states are merged (no `solved` event if the puzzle
  was solved and reset in between).
- A node without status for 3 s is published with `"online":false`.
- Commands: `hq/v1/<site>/<room>/<device>/puzzle/node<N>/cmd/{start,stop,reset,solve}`.
  `solve` solves with reason `gm_override`. The payload is ignored.
- State (retained in the contract) goes to `.../puzzle/node<N>/state`; the
  events `solved`, `attempt` and `fault` to `.../event`.

## Running

```bash
# in-process bus ("loop:<name>") only works inside one process; use SocketCAN:
sudo ip link add dev vcan0 type vcan && sudo ip link set up vcan0

ER_CAN_IFACE=vcan0 ER_NODE_ID=1 build/examples/bin/escape_room_node      # keys: s solve, c clear, q quit
ER_CAN_IFACE=vcan0 ER_MQTT_URL=mqtt://127.0.0.1:1883 build/examples/bin/escape_room_gateway
mosquitto_pub -t hq/v1/site1/room1/gw1/puzzle/node1/cmd/start -m '{}'
```

Tests: `escape_room_tests` (label `escape_room`) puts a gateway and two nodes on
the virtual bus and checks: node state reaches the gateway and MQTT; a command
changes the node state; losing the heartbeat triggers the node's fail-safe; an
inactive node never times out; the heartbeat is forwarded only with a game
master; a silent node is reported offline. The HAL has two controllers, so the
two test nodes share one `hq_can` instance (legal: consumers and transmit are
per instance); on hardware each node is its own MCU.

Verified by hand on 2026-12-18: node and gateway on the bench `can0`
(CANable), mosquitto on localhost: `start` and `solve` over MQTT changed the
node, the gateway published the state and the `solved` event.

## Findings

Places where the example worked around the platform, as input for ARCH-22 and
ARCH-30. No platform component was changed for the example itself; findings 1
and 2 were fixed in the platform afterwards.

1. **Resolved: `mqtt_app_post_data()` had no retain flag.** The contract wants
   the puzzle state retained; the hq_mqtt adapter used to drop it, so a late
   subscriber saw no state until the next change. `mqtt_app_publish()` now
   takes the retain flag and the gateway publishes through it.
2. **Resolved: `mqtt_app_subscribe()` blocked and could not be called from the
   connect callback** (it runs on the task that delivers the SUBACK: timeout,
   and the subscription is dropped). The gateway now registers its filters once
   with `mqtt_app_subscribe_persistent()`, which never waits for a SUBACK and
   restores the subscriptions on every connect.
3. **No MQTT without `HQ_NET` + `HQ_WIFI`.** The gateway has no use for Wi-Fi
   on POSIX (the network is the host's), yet the profile has to enable it, and
   the product must call `MongooseProcess_Init()` itself. A gateway on
   Ethernet (H7) needs a way to have MQTT over a network that is not Wi-Fi.
4. **No wall clock.** `ts` is uptime in milliseconds, not epoch time, and
   `expires_at` cannot be checked, and QoS 1 redelivery of an old command is
   applied again. `command_id` / `corr_id` are ignored: no
   idempotency, no replay protection. The contract also has no result topic
   for puzzle commands (only `device_command_result`), so none is published.
5. **A node is a puzzle id, not a device.** The gateway publishes each CAN node
   as `puzzle/node<N>` of one device (`gw1`). There is no per-node availability
   or health topic, so offline is a field of the state. This is the case
   ARCH-22 (sub-devices) has to solve.
6. **No lifecycle for the CAN side.** `hq_app_state` gates know the network and
   the broker, not the bus. The gateway has no state machine: it sends
   heartbeats from the first loop, before the broker is up. ARCH-30.
7. **Domain logic has no thread model.** `hq_puzzle` and `hq_liveness` are not
   thread-safe by design, so the node funnels CAN callbacks through a
   single-producer ring into one stepping task, which applies commands in
   arrival order.
8. **`hq_puzzle_gpio_input` has no debounce and no timeout use.** `tick()` and
   the puzzle timeout are not used here.
