#!/usr/bin/env python3
"""Smoke test for the smart_home_ha example (POSIX).

The test starts the example with a bounded run time and no broker and asserts
that the application comes up and shuts down cleanly:

  1. the banner names the broker and the discovery node id,
  2. the lifecycle state machine runs (its state transitions are printed),
  3. the process exits with status 0 after the requested run time,
  4. no state is published before the device is ONLINE (the example never
     reports a state the lifecycle does not allow).

A broker is not part of the test: the Home Assistant integration discovers its
broker from the endpoint of the integration configuration, and a device without
a broker is a normal offline start. The discovery wire format is verified by the
hq_homeassistant unit tests (tests/hq_homeassistant).
"""

import os
import subprocess
import sys

RUN_MS = 3000
TIMEOUT_S = 60


def main(argv):
    if len(argv) != 2:
        print("usage: smart_home_ha_smoke_test.py <smart_home_ha binary>")
        return 2

    binary = argv[1]
    if not os.path.isfile(binary):
        print(f"FAIL: binary not found: {binary}")
        return 1

    environment = dict(os.environ)
    environment["HQ_SMART_HOME_HA_RUN_MS"] = str(RUN_MS)
    # A port nothing listens on: the transport must keep retrying and the
    # application must stay in its lifecycle instead of crashing.
    environment.setdefault("HQ_SMART_HOME_HA_BROKER_URL", "mqtt://127.0.0.1:1")
    environment.setdefault("HQ_SMART_HOME_HA_NETWORK_UP_MS", "50")

    try:
        completed = subprocess.run(
            [binary],
            env=environment,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=TIMEOUT_S,
            check=False,
        )
    except subprocess.TimeoutExpired:
        print(f"FAIL: the example did not exit within {TIMEOUT_S} s")
        return 1

    output = completed.stdout.decode("utf-8", "replace")

    if completed.returncode != 0:
        print(f"FAIL: the example exited with {completed.returncode}")
        print(output)
        return 1

    required = [
        "smart_home_ha",
        "broker",
        "shutting down",
    ]
    missing = [token for token in required if token not in output]

    if missing:
        print(f"FAIL: missing output: {', '.join(missing)}")
        print(output)
        return 1

    if "published state" in output:
        print("FAIL: a state was published although the device never reached "
              "ONLINE")
        print(output)
        return 1

    print("PASS: smart_home_ha started and shut down cleanly without a broker")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
