#!/usr/bin/env python3
"""Capture ESP32 UART output without a terminal (idf.py monitor needs a TTY).

Resets the chip through RTS (EN) with DTR released, so GPIO0 stays high and
the chip boots the application, not the ROM download mode. Reads for --time
seconds and can type CLI lines into the hq_cmd shell. ANSI colour codes, CRs
and the NUL bytes the UART emits during reset are removed, so the output can
be grepped.

Run it with the ESP-IDF Python (it has pyserial):
    . $IDF_PATH/export.sh >/dev/null && python esp_log.py -p /dev/ttyUSB1 -t 10
    python esp_log.py -t 12 --cmd "can status 0" --cmd "can dump 0 3000" --cmd-delay 5

Exit code 2 if the port cannot be opened (busy: another monitor holds it).
"""
import argparse
import re
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial missing: source $IDF_PATH/export.sh and use its python")

ANSI = re.compile(rb"\x1b\[[0-9;]*[A-Za-z]")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-p", "--port", default="/dev/ttyUSB1")
    ap.add_argument("-b", "--baud", type=int, default=115200)
    ap.add_argument("-t", "--time", type=float, default=10.0,
                    help="seconds to read (default 10)")
    ap.add_argument("--no-reset", action="store_true",
                    help="attach to the running firmware, do not reset")
    ap.add_argument("--cmd", action="append", default=[],
                    help="CLI line to send; repeat for several (1 s apart)")
    ap.add_argument("--cmd-delay", type=float, default=3.0,
                    help="seconds after start before the first --cmd")
    ap.add_argument("-o", "--out", help="write to file instead of stdout")
    a = ap.parse_args()

    try:
        s = serial.Serial(a.port, a.baud, timeout=0.1)
    except serial.SerialException as e:
        print(f"cannot open {a.port}: {e}", file=sys.stderr)
        return 2

    out = open(a.out, "wb") if a.out else sys.stdout.buffer
    if not a.no_reset:
        s.dtr = False   # GPIO0 high: normal boot
        s.rts = True    # EN low: hold the chip in reset
        time.sleep(0.1)
        s.rts = False   # release EN
    start = time.monotonic()
    pending = list(a.cmd)
    next_cmd = start + a.cmd_delay
    try:
        while time.monotonic() - start < a.time:
            data = s.read(4096)
            if data:
                data = ANSI.sub(b"", data)
                out.write(data.replace(b"\r", b"").replace(b"\x00", b""))
                out.flush()
            if pending and time.monotonic() >= next_cmd:
                s.write(pending.pop(0).encode() + b"\r\n")
                next_cmd = time.monotonic() + 1.0
    except KeyboardInterrupt:
        pass
    finally:
        s.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
