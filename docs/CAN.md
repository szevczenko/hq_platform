# CAN: wiring, bring-up and tests

Layers: `hal_can.h` (controller API) -> `hq_can` (service: dispatch, transmit,
bus-off policy). Applications and protocol stacks use `hq_can`.

## ESP32 (on-chip TWAI)

Profile: `defconfig/esp_can.defconfig` (`CONFIG_HQ_HAL_CAN=y`, `CONFIG_HQ_CAN=y`).
Bitrate 500 kbit/s is the default of `hq_can_config_default()`.

The TWAI controller works at logic level: a CAN transceiver is always needed.

| ESP32 pin (`esp_can` profile) | Transceiver | Notes |
| ------------------- | ----------- | ----- |
| GPIO5 (`CONFIG_HQ_HAL_CAN_TWAI_TX_GPIO`) | TXD (labelled CAN TX on Waveshare boards) | the Kconfig default is 17 |
| GPIO4 (`CONFIG_HQ_HAL_CAN_TWAI_RX_GPIO`) | RXD (labelled CAN RX on Waveshare boards) | the Kconfig default is 18 |
| 3V3 | VCC | use a 3.3 V transceiver (e.g. SN65HVD230); a 5 V TJA1050 needs a level shifter on RXD |
| GND | GND | common ground with the other node |

CANH/CANL go to the other node (CANH-CANH, CANL-CANL). The bus needs a 120 ohm
termination at each of its two ends.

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
dictionary is global, so one CANopen node per process. Not built:
storage to non-volatile memory, LSS, SDO client, LED indicators, ASCII gateway,
SRDO. This is a communication building block, not a functional-safety element.
The escape-room reference (`examples/escape_room`) is the first user; its COB-ID
layout is documented in its README.
