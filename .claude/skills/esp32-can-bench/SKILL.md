---
name: esp32-can-bench
description: Build, flash and read logs from the ESP32 on the bench, and test the CAN bus with the CANable USB-CAN adapter (can0, slcan). Use when asked to flash or run firmware on the ESP32, collect its serial logs, run can_demo, send or watch CAN frames, run hal_can_socketcan_tests on a real bus, or debug CAN wiring/bus errors.
---

# ESP32 + CAN bench

Verified on 2026-12-18 with ESP-IDF v5.5.4 (results: `reference/bench-notes.md`).
One-time host setup (sudo, done by the user): `reference/host-can-setup.md`.

## Rules

- Never run `sudo` yourself. Give the user the command and wait.
- Flash only when the user asked for it in this conversation (it replaces the
  firmware on their board).
- Build dirs go in the session scratchpad, not in the repo.
- `idf.py monitor` needs a TTY and does not work here. Use
  `scripts/esp_log.py` to read the serial output.

## Bench

| What | Device | Notes |
|---|---|---|
| ESP32-WROOM-32 (ESP32-D0WD-V3) via FT2232 (ESP-Prog) | `/dev/ttyUSB1` (`...FTDI_Dual_RS232-HS-if01-port0`) | `ttyUSB0` = `if00` = JTAG, not the console |
| CANable 2.0, slcan firmware (`16d0:117e`) | `/dev/ttyACM0` → `can0` | udev + `slcan@ttyACM<n>.service`, 500 kbit/s |
| CAN transceiver: Waveshare module | ESP **GPIO5 → TXD, GPIO4 → RXD** | `defconfig/esp_can.defconfig`; Kconfig defaults 17/18 are for other boards |

Port names move after re-plugging. Check them first:

```bash
ls -l /dev/serial/by-id/
ip -details -statistics link show can0     # want: UP, ERROR-ACTIVE
systemctl is-active 'slcan@ttyACM0.service'
```

`bitrate 0` in `ip -details` is normal for slcan (the rate is set by
`slcand -s6`). If `can0` is missing, see `reference/host-can-setup.md`.

## Build

```bash
. /home/dmyshe@ad.global/projects/esp-idf-v5.5.4/export.sh >/dev/null 2>&1
B=<scratchpad>/can_demo_build
cd examples/esp/can_demo
idf.py -B $B set-target esp32     # only for a new build dir (~16 s)
idf.py -B $B build                # ~75 s clean, 0 compiler warnings
```

- The pins and `HQ_*` options come from `defconfig/esp_can.defconfig`
  (`HQ_DEFCONFIG` in the example's `CMakeLists.txt`).
- `idf.py` writes `examples/esp/can_demo/sdkconfig` (gitignored). It keeps
  ESP-IDF and `can_demo` menu options across builds: delete it after changing
  `sdkconfig.defaults` or when switching loopback on/off.
- Expected: "smallest app partition is nearly full (3% free)". This warning
  is known and is not a failure.
- Other ESP examples (`examples/esp/*`) build the same way. Profile gate for
  all ESP profiles: `scripts/check_profiles.sh` (needs `IDF_PATH`).

### Loopback image (no bus needed)

```bash
echo CONFIG_CAN_DEMO_LOOPBACK=y > $B.loopback
rm -f sdkconfig
idf.py -B ${B}_lb -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;$B.loopback" build
rm -f sdkconfig   # so the next normal build does not inherit loopback
```

Boot log then says `LOOPBACK mode`, and the node receives its own heartbeat.
On the classic ESP32 the controller reads its own bits from the RX pin, so
loopback works with the transceiver connected, or with TX wired to RX.
Without either, `rx=0` and TEC rises.

## Flash

```bash
idf.py -B $B -p /dev/ttyUSB1 -b 921600 flash      # ~17 s
```

Check: `Hash of data verified.` three times and `Hard resetting via RTS pin`.
"Port is busy" means another process holds the port. Ask the user to close
their monitor; do not kill processes you did not start.

## Logs

```bash
S=.claude/skills/esp32-can-bench/scripts/esp_log.py
python $S -p /dev/ttyUSB1 -t 10                    # reset + 10 s of boot log
python $S -t 15 --no-reset                         # attach without reset
python $S -t 12 --cmd "can status 0" --cmd "can dump 0 3000" --cmd-delay 5
python $S -t 30 -o <scratchpad>/esp.log            # to file, then grep
```

Use the IDF Python (after `export.sh`), because the system Python has no pyserial.
Exit code 2 means the port could not be opened.

Healthy `can_demo` boot:

```
can_demo: TWAI TX=GPIO5 RX=GPIO4, 500 kbit/s
can health: stopped -> ok
can_demo: CAN started
hq>
can: health=ok tec=0 rec=0 tx=5 ... failed=0        <- every 5 s
```

The `spi_flash: Detected size(4096k) larger than ... (2048k)` warning is
known and harmless. Typed CLI lines can be echoed garbled (`cann  status 0`)
when they interleave with log output; the command still runs.

## can_demo protocol

- Heartbeat: id `0x7F0`, 4 bytes, big-endian counter, every 1 s (restarts at
  0 after reset, which is a quick proof that the reset happened).
- Echo: a frame with id `0x100` comes back as `0x101` with the same data.
- Every received frame is printed: `rx std 100 [4] DE AD BE EF`.
- CLI (`hq_cmd`): `can status [bus]`, `can send <bus> <id> [-e] [byte ...]`
  (hex bytes), `can dump <bus> [ms]`, `help`.

## CAN tests from the host

```bash
candump -ta -x can0                  # everything; Ctrl-C (use timeout N here)
candump -ta -x can0,7F0~7FF          # hide the heartbeat
candump -ta -x can0,7F0:7FF          # only the heartbeat
cansend can0 100#DEADBEEF            # echo request -> expect 101#DEADBEEF
cansend can0 12345678#0102           # extended id (8 hex digits)
cangen can0 -g 10 -n 100             # 100 random frames, 10 ms gap
```

`candump -x` marks direction: `TX` = sent by this host, `RX` = from the bus.
SocketCAN echoes own frames locally, so seeing your own `TX` line does not
prove that the frame reached the bus. The proof is an `RX` reply, or the
frame showing up in the ESP log.

Non-interactive end-to-end check (pattern used for the bench notes):

```bash
timeout 15 candump -ta -x can0 > $T/candump.txt &
python $S -t 14 --cmd "can status 0" --cmd-delay 8 -o $T/esp.log &
sleep 5; cansend can0 100#DEADBEEF; sleep 1; cansend can0 12345678#0102; wait
```

Pass criteria:
- heartbeat `7F0` lines arrive about once per second;
- `101 [4] DE AD BE EF` arrives about 1 ms after the `100` TX;
- the ESP prints both frames;
- `can status 0` shows `state=error-active tec=0 rec=0 ... tx_err=0`.

ESP → host via CLI: `--cmd "can send 0 0x321 11 22 33"` should produce
`RX 321 [3] 11 22 33` in candump; `-e` sends an extended id.

### HAL tests on the real bus

```bash
HQ_TEST_CAN_IFACE=can0 <build>/tests/hal_can_socketcan_tests   # 13 tests
```

Build these from a POSIX build with tests (`-DHQ_DEFCONFIG=defconfig/posix.defconfig
-DHQ_BUILD_TESTS=ON`, targets `hal_can_tests hal_can_socketcan_tests
hq_can_tests hal_can_twai_tests`). With the ESP running `can_demo`, the
ESP is the node that ACKs the frames; a bus with only the adapter on it
gives no ACK. Exit code 77 means the interface is missing (skip).

## Troubleshooting (seen on this bench)

| Symptom | Cause / fix |
|---|---|
| ESP `rx=0`, TEC climbs, host sees no ACK | Wrong pins / TX-RX swapped. GPIO25/26 did not receive on this board; GPIO5/4 work. |
| Errors with good pins | Termination: exactly two 120 Ω, one at each end. A Waveshare jumper shorted CANH-CANL. Check jumpers before anything else. |
| Bus errors, floating levels | Common ground between adapter and ESP. |
| `can0` gone after re-plug | Adapter is now `ttyACM<n>`. `systemctl status 'slcan@*'`; the user runs `sudo udevadm trigger` or starts `slcan@ttyACM<n>`. |
| `BindsTo=dev-ttyACM1.device` dependency failed | Same: unit started for an old port name. |
| ESP receives each frame several times | Fixed in `hal_can_twai.c` (one read per `on_rx_done`); covered by `hal_can_twai_tests`. If seen again, check that change. |
| `bus-off` | `can status` shows `bus_off_events`; `hq_can` recovers by itself (bounded retries), else `hq_can_recover()`. Host side: `ip -s -d link show can0`. |
| Different bitrate | Host: `slcand -sN` (s4=125k, s5=250k, s6=500k, s8=1M) in the unit; ESP: `config.hal.bitrate` in `main.c`. Both sides must match. |

Wiring and design: `docs/CAN.md`. Backlog: ARCH-10/ARCH-11 in
`docs/ARCHITECTURE_BACKLOG.md`.
