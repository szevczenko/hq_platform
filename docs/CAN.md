# CAN: wiring, bring-up and tests

Layers: `hal_can.h` (controller API) -> `hq_can` (service: dispatch, transmit,
bus-off policy). Applications and protocol stacks use `hq_can`.

## ESP32 (on-chip TWAI)

Profile: `defconfig/esp_can.defconfig` (`CONFIG_HQ_HAL_CAN=y`, `CONFIG_HQ_CAN=y`).
Bitrate 500 kbit/s is the default of `hq_can_config_default()`.

The TWAI controller works at logic level: a CAN transceiver is always needed.

| ESP32 pin (`esp_can` profile) | Transceiver | Notes |
| ------------------- | ----------- | ----- |
| GPIO5 (`CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO`) | TXD (labelled CAN TX on Waveshare boards) | the Kconfig default is 17; a strapping pin on esp32, see below |
| GPIO4 (`CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO`) | RXD (labelled CAN RX on Waveshare boards) | the Kconfig default is 18 |
| 3V3 | VCC | use a 3.3 V transceiver (e.g. SN65HVD230); a 5 V TJA1050 needs a level shifter on RXD |
| GND | GND | common ground with the other node |

CANH/CANL go to the other node (CANH-CANH, CANL-CANL). The bus needs a 120 ohm
termination at each of its two ends.

`defconfig/esp_can.defconfig` keeps TWAI TX on GPIO5, which is a strapping pin
on esp32, to match the bench wiring. On a new board prefer a pin without a
strapping function.

On a WROVER module or board (e.g. ESP-WROVER-KIT) GPIO16 and GPIO17 belong to
PSRAM, and GPIO18 is shared with the LCD and the camera connector: choose other
pins there. ESP32-WROOM-32 has GPIO4 and GPIO5 free.

Note: on the test board GPIO25 and GPIO26 did not carry the bus signal with the
Waveshare module (no RX reception), while GPIO4 and GPIO5 work. Use the pins that
are free on your board and check them with the loopback test first.

## Linux host (SocketCAN)

The POSIX backend talks to any SocketCAN interface. Select it per controller
with `hal_posix_can_bind(0, "can0")` or `HQ_CAN0_IFACE=can0`; the default is the
in-process virtual bus.

```
# virtual interface, no hardware
sudo modprobe vcan && sudo ip link add dev vcan0 type vcan && sudo ip link set up vcan0

# USB adapter running gs_usb/candlelight firmware
sudo ip link set can0 down
sudo ip link set can0 type can bitrate 500000
sudo ip link set can0 up

# USB adapter running slcan firmware: the bitrate is set by slcand (-s6 = 500k)
sudo slcand -o -c -s6 /dev/ttyACM0 can0 && sudo ip link set can0 up
```

## Tests

| Test | What it covers | Needs |
| ---- | -------------- | ----- |
| `hal_can_tests` | HAL contract on the virtual bus | nothing |
| `hal_can_socketcan_tests` | the same on SocketCAN; skipped (exit 77) without the interface | `vcan0`, or `HQ_TEST_CAN_IFACE=<iface>` |
| `hal_can_twai_tests` | ESP dispatcher and TWAI backend against a driver test double | nothing |
| `hq_can_tests` | `hq_can` service on the virtual bus | nothing |
| `hq_j1939_tests` | `hq_j1939` on the virtual bus with a fake protocol clock: claim, contention, BAM, RTS/CTS, timeouts | nothing |

`hal_can_socketcan_tests` on a real adapter needs a second node on the bus that
ACKs frames (for example the ESP32 with a transceiver); without one the kernel
transmit queue does not drain and `test_frames_arrive_in_order` reports
`HAL_ERR_QUEUE_FULL`. Run it on `vcan0` otherwise.

Diagnostics from the command line (`hq_cmd`): `can status`, `can send`,
`can dump` (see `docs/HQ_CMD.md`).

## J1939 (`hq_j1939`)

`hq_j1939` sits on one `hq_can` instance and is one node (one NAME, one
address). It provides the address claim (the lower NAME wins; an
arbitrary-address-capable node moves to 128..247, otherwise it reports
`cannot-claim`), `hq_j1939_send()` / `on_message` for parameter groups, and the
transport protocol for 9 .. `CONFIG_HQ_J1939_MAX_MESSAGE` bytes (BAM to the
global address, RTS/CTS to a specific one). It has no PGN catalogue: the
application encodes its own. It is a communication building block, not a
functional-safety element. ISOBUS is not covered.

Time-dependent work (claim wait, BAM pacing, timeouts) advances in
`hq_j1939_poll()`, called from one task at least every 10 ms. Note that the
arbitrary-address bit is bit 63 of the NAME, so a capable node always has a
numerically higher NAME than a non-capable one and loses a conflict with it.

## CANopen (`hq_canopen`)

`HQ_CANOPEN` adds CANopenNode (`third_party/CANopenNode`, Apache-2.0, v4.1)
on top of `hq_can`: the stack core (NMT/heartbeat, SDO server, PDO, emergency,
SYNC, TIME) and a driver (`CO_driver_target.h`, `hq_canopen_driver.c`) that
sends with `hq_can_send()` and receives through one `hq_can` consumer. Frames
`hq_can` refuses are kept and retried by `CO_CANmodule_process()`; bus health
maps to the stack's error status.

The object dictionary belongs to the product, and CANopenNode's `CANopen.c`
includes it, so a product compiles `${HQ_CANOPEN_NODE_SOURCE}` with its own
`OD.c` and uses `hq_canopen` for the rest (see `examples/escape_room/CMakeLists.txt`).
The stack allocates its objects with `calloc` once in `CO_new()`; the object
dictionary is global, so one CANopen node per process. The SDO client and its
FIFO support are optional through `HQ_CANOPEN_SDO_CLIENT`, which
`HQ_CAN_GATEWAY` selects for non-blocking node identification. Not built:
storage to non-volatile memory, LSS, LED indicators, ASCII gateway and SRDO.
This is a communication building block, not a functional-safety element. The
escape-room reference (`examples/escape_room`) is the first user; its COB-ID
layout is documented in its README.

### Contract-generated application objects

`tools/codegen/canopen_map.py` maps a validated `DeviceContract` with
`map_device(device)`. It returns the application objects,
event layouts and TPDO layouts; it does not write `OD.c` or `OD.h`. All indices
and payload offsets are computed from declaration order, so products do not
maintain a second, hand-written index table.

The optional identity configuration is a top-level device-descriptor section:

```yaml
device:
  id: er_rfid_node
  name: RFID reader node
canopen:
  vendor_id: 0x1234       # optional, default 0
  product_code: 0x42      # optional, default: hash of the contract id
  tpdo_event_timer_ms: 1000  # optional, default 1000, 0 = off, max 65535
```

The two identity values are unsigned 32-bit integers. Identity object `0x1018` contains
vendor ID (subindex 1), product code (2), revision number (3, the numeric
`contract_rev`) and serial number (4, supplied by the application).

The product code is the first 8 hex digits of SHA-256 of the contract id
(`device.id`), so it names the product and does not change when the contract is
edited; `canopen.product_code` overrides it. The gateway reads the identity and
compares both numbers with its generated tables:

| Product code | Revision | Child published by the gateway |
| --- | --- | --- |
| known | equal | decoded: state, events and commands |
| known | different | meta of the gateway's contract with `"revision_mismatch": true`; TPDOs are not decoded, commands are answered with code `revision_mismatch` |
| unknown | any | `"unsupported": true`, no entities |

The child keeps its slot in the node table in all three cases, its availability
is tracked and the gateway still writes `game` to it.

| Index | Object | Access and layout |
| ----- | ------ | ----------------- |
| `0x2000` | liveness timeout | read/write `uint32`, subindex 1 |
| `0x2001` | game active | read/write boolean, subindex 1 |
| `0x2002` | fail-safe flag | read-only boolean, subindex 1 |
| `0x2003` | reset | write-only `uint8`, subindex 1; any value triggers |
| `0x2004` | event FIFO of a device with events | see below |
| `0x2100 + k` | state record of zero-based entity `k` | read-only fields at subindices 1..N |
| `0x2200 + k` | command `k` | write-only trigger at subindex 1, parameters at 2..N |
| `0x2300 + k` | parameter `k` | read/write value at subindex 1 |

Decision: every command and every parameter has an object of its own, allocated
per item (`0x2200 + k`, `0x2300 + k`) from the declaration order. There is no
shared command or parameter object that carries a selector, so the index alone
names the item and each subindex keeps one fixed data type.

Commands are numbered in device declaration order followed by each entity's
commands in entity declaration order. The implicit commands have no command
record: `configure` writes the selected parameter object directly, `game` writes
`active` to `0x2001` and `reset` writes `0x2003`. The gateway table lists `game`
and `reset` as commands of every node. Parameters
are numbered in the same device-then-entity order. Commands and parameters are
SDO-only and never appear in a TPDO. A command is invoked by writing its
parameters and then its trigger.

The node validates a command in the trigger write (and in the `0x2003` write),
answers it, and executes an accepted command in its next step. A success answer
means that the command was accepted; the handler of the device can still refuse
it, and the master is not told. A refused command is dropped together with its
written parameters.

| SDO abort | The command object refuses because |
| --------- | ---------------------------------- |
| `0x08000021` | the node is not NMT operational; checked first, on every write to a command object or to `0x2003` |
| `0x06090030` | a parameter is outside its range or enum |
| `0x08000020` | a required parameter was not written |
| `0x08000022` | fail-safe is latched and the command drives an output; checked after the parameters |
| `0x060A0023` | the command queue of the node is full |

`game` (`0x2001`) and the parameter objects do not depend on the NMT state.

A parameter written over SDO is in use when the node answers; the node saves it
to its parameter store afterwards, in its step, one parameter a step, so that
the flash write does not count against the SDO timeout of the master. A failed
save does not abort the write: it is logged and counted
(`hq_entity_canopen_param_save_failures()`), and writing the parameter again
retries it. A power cut between the answer and the save loses the new value.

#### Game state in the gateway

The `game` command of the gateway is answered `ok` as soon as the gateway has
accepted it. It does not wait for the nodes, and the result says nothing about
them. The gateway keeps the game state and writes `0x2001` of every identified
node until that node acknowledges it:

* after an abort or a timeout the write is repeated with a back-off from 100 ms,
  doubled up to 5 s; after `0x08000021` it is repeated when the node's heartbeat
  reports NMT operational;
* a node that is identified again (boot-up), or heard again after its heartbeat
  timed out, is written the current state; nothing is written to a silent node;
* the write is not a queued command, so the commands of the node are served
  between two attempts.

While a write to a node has failed and not yet succeeded, the state document of
the child holds `"game_sync": {"pending": true}` beside the entity objects; no
entity may have that id. A child without a decoded state document (unsupported
or revision mismatch) has no such member; the gateway logs the first failure.
A `game` command addressed to one child writes that node once and does not
change the state the gateway keeps.

Event codes are 1-based in each entity's event declaration order. An event
travels in one record of the event FIFO, with a data area of 8 bytes. Each
event's fields are packed from offset zero of that area; `EventMapping` records
their types, sizes and offsets. There is no event record per entity and no event
TPDO: events are read by SDO only.

An entity with state fields uses a TPDO containing those fields, packed without
padding at consecutive byte offsets. A `uid` state field fills 8 bytes, so it
gets a TPDO of its own, after the one with the other state fields. An entity
without state has no TPDO. The RFID reader therefore has two TPDOs, `present`
then `uid`, followed by the one of the event FIFO.

The scalar widths used for packing are boolean 1 byte, `uint`/`int`/`float` 4
bytes, and enum 1, 2 or 4 bytes according to its value count. A string state is
accepted only when its field ID is `uid`. Other string event data occupies 6
bytes. Command and parameter strings are SDO-only; their mapping size is `None`
because the contract format declares no string length. A state payload over 8
bytes (without `uid`), event payload over 8 bytes, non-`uid` string state, event
data field named `event_id`, or exhausted index/subindex range is rejected with
a `ContractError` naming the entity, command or event.

#### Event FIFO

Every event of the device is queued until the master acknowledges it, up to
`CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO` events (default 8). The object shows the
oldest unacknowledged record:

| Subindex | Content | Access |
| --- | --- | --- |
| 1 | `seq` of the oldest record, `uint32`, counted from 1; 0: the FIFO is empty | ro |
| 2 | zero-based entity, `uint8` | ro |
| 3 | event code, `uint8` | ro |
| 4 | data length, `uint8` | ro |
| 5 | data, 8 bytes, unused bytes zero | ro |
| 6 | acknowledge: the master writes the `seq` it has read, which removes that record; any other value is ignored | wo |
| 7 | `seq` of the newest queued event | ro, TPDO |
| 8 | events lost, `uint16`, saturating | ro, TPDO |
| 9 | boot id of the node, `uint32`: random, drawn when the adapter starts | ro |

An event that finds the FIFO full is dropped and counted, so the oldest record
never changes between the reads of its objects. The device TPDO of the FIFO
follows the TPDOs of the entities and carries subindex 7 at offset 0 and
subindex 8 at offset 4 (6 bytes). The gateway reports a count above zero in the
state document of the child as `"events_lost": {"count": <n>}`, beside the
entity objects; no entity may have that id.

The gateway decodes at most 8 entity TPDOs, so a contract that needs more is
rejected; the FIFO TPDO does not count. It does count towards the COB-ID bases
of `canopen.extra_tpdo_cob_ids`.

#### Events in the gateway

The gateway reads the FIFO when it has identified a node (and after the node was
silent) and whenever subindex 7 of the TPDO changes; it does not poll. For each
record it reads subindex 9, then 1 to 5, publishes the child event and writes
the `seq` to subindex 6, until subindex 1 reads 0; then it reads subindex 8. The
transfers share the SDO client with commands, which go between two records. A
record that could not be published stays on the node and is retried; one whose
acknowledge was lost is not published twice. A boot-up of the node resets what
the gateway remembers of its FIFO.

The data of every CAN child event holds `event_id`,
`<device_id>-<boot id of the node, 8 hex digits>-<seq>`, beside the fields of the
event. It stays the same when a record is read again, also after a restart of
the gateway, so a consumer de-duplicates on it. (The `event_id` of the MQTT
envelope is the one of the gateway's own session.)

#### RFID uid

The `uid` string of a state or event field is lowercase hex text in the entity
runtime and on MQTT. On CAN it is 8 bytes (an octet string): one length byte and
up to 7 raw bytes, unused bytes zero. Length 0 means no uid. `hq_entity_canopen`
converts from text and the gateway converts back. A uid of more than 7 bytes (a
10-byte card) is not shortened: the node stores length 0, queues nothing for
its `tag_detected` event and counts it
(`hq_entity_canopen_rejected_uids()`); `present` is still reported.

The RFID block treats a different uid read without an empty poll in between as a
card swap: `tag_removed`, then `tag_detected`.

TPDO1..4 use COB-ID bases `0x180`, `0x280`, `0x380` and `0x480`; the
object-dictionary generator adds the node ID. The device contract supplies the
bases for TPDO5 onwards in `canopen.extra_tpdo_cob_ids`, in TPDO order; they are
part of `contract_rev`. A mapping that needs more than four TPDOs without enough
bases is rejected. One function, `canopen_map.validate_cob_id_bases`, checks every
base for both the object-dictionary and the gateway-table generators. It rejects
`0x000`, `0x080`–`0x0FF` (SYNC, EMCY), `0x200`–`0x27F` (RPDO1 command frames sent
by the gateway), `0x580`–`0x67F` (SDO), `0x700`–`0x7FF` (heartbeat, LSS), bases
that are not a multiple of `0x80` (node-aligned) and duplicates, including
duplicates of the four default bases. TPDO `n` also determines its communication object
`0x1800 + n - 1` and mapping object `0x1A00 + n - 1`.

Every TPDO is event-driven (transmission type `0xFE`): a node sends it when its
data changes and repeats it when the event timer (subindex 5) expires without a
change. `canopen.tpdo_event_timer_ms` sets that period for all TPDOs of the
device (default 1000 ms, 0 turns it off, at most 65535); it is part of
`contract_rev` when written in the contract. The inhibit time is 0. A repeated
FIFO TPDO carries the same newest `seq`, so the gateway does not read the FIFO
again.
