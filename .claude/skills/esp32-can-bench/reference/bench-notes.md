# Bench run 2026-12-18

Every command in `SKILL.md` was run on the bench in this order. Results:

| Step | Command | Result |
|---|---|---|
| Ports | `ls -l /dev/serial/by-id/` | FT2232 `if00`→ttyUSB0 (JTAG), `if01`→ttyUSB1 (ESP console); CANable2→ttyACM0 |
| can0 | `ip -details link show can0` | UP, ERROR-ACTIVE, `bitrate 0` (slcan), `slcan@ttyACM0` active |
| set-target | `idf.py -B $B set-target esp32` | OK, 16 s |
| build | `idf.py -B $B build` (can_demo, IDF v5.5.4) | OK, 75 s, 0 compiler warnings; app partition 3% free (warning) |
| flash | `idf.py -B $B -p /dev/ttyUSB1 -b 921600 flash` | OK, 17 s, ESP32-D0WD-V3 rev 3.0, 3x hash verified |
| boot log | `esp_log.py -t 14` | `TWAI TX=GPIO5 RX=GPIO4, 500 kbit/s`, `stopped -> ok`, `CAN started` |
| heartbeat | `candump -ta -x can0` | `7F0 [4] 00 00 00 00` … one per 1.000 s, counter starts at 0 after reset |
| echo | `cansend can0 100#DEADBEEF` | `101 [4] DE AD BE EF` 1.3 ms later; ESP prints `rx std 100 [4] DE AD BE EF` |
| extended id | `cansend can0 12345678#0102` | ESP prints `rx ext 12345678 [2] 01 02` |
| CLI status | `--cmd "can status 0"` | `health=ok state=error-active tec=0 rec=0`, `rx=2 tx=9 tx_err=0`, `bus_off_events=0` |
| CLI send std | `--cmd "can send 0 0x321 11 22 33"` | `sent`; host `RX 321 [3] 11 22 33` |
| CLI send ext | `--cmd "can send 0 0x1ABCDE -e 01"` | `sent`; host `RX 001ABCDE [1] 01` |
| CLI dump | `--cmd "can dump 0 3000"` + host `222#AA`, `1F000001#BBCC` | both shown, `2 frame(s) shown, 0 dropped` |
| filters | `candump can0,7F0~7FF` / `can0,7F0:7FF` | hides / shows only the heartbeat |
| HAL tests | `HQ_TEST_CAN_IFACE=can0 hal_can_socketcan_tests` | 13 tests, 0 failures |
| host counters | `ip -s -d link show can0` | 0 bus errors, 0 bus-off; RX `dropped 38`: cumulative since the interface came up; not checked whether it grew during this run |
| loopback config | `-D SDKCONFIG_DEFAULTS="sdkconfig.defaults;<file>" reconfigure` | `CONFIG_CAN_DEMO_LOOPBACK=y`; normal build after `rm sdkconfig` back to `n` (not flashed today) |

## Findings during this run

- `idf.py monitor` cannot run without a TTY. `scripts/esp_log.py` does the
  same job with an RTS reset, a timed read and CLI input.
- After a reset the UART emits NUL bytes. Without filtering them, `grep`
  treats the log as binary and prints nothing. `esp_log.py` strips them.
- The system Python has no pyserial, so use the IDF Python after `export.sh`.
- `idf.py` writes `sdkconfig` into the example directory (gitignored), and
  that file keeps menu options across builds.
- CLI echo can interleave with the periodic status line (`cann  status 0`).
  This is cosmetic.
- The `can` CLI commands are now confirmed on the ESP itself, not only on
  the host.

## History (bring-up, 2026-12-17/18)

- GPIO25/26 never received on this board, with two different modules.
  GPIO5 (TX) and GPIO4 (RX) work.
- A jumper on the Waveshare module shorted CANH and CANL. Use exactly two
  120 Ω terminations, one per bus end.
- A common ground between the adapter and the ESP is needed.
- In loopback mode with nothing on the RX pin, the ESP got `rx=0`: the
  controller reads its bits back from the RX pin.
- The TWAI driver returned a stale frame with `ESP_OK` on an empty buffer.
  A read loop in `on_rx_done` duplicated frames (rx=112 for tx=15). The
  callback now reads one frame, and `hal_can_twai_tests` has a regression
  case for this.
- IDF issue #18477 (`prop_seg` in the legacy `driver/twai.h`) does not
  affect us: we use `esp_driver_twai` with `bitrate` only. No IDF upgrade
  is needed.
