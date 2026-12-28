#!/usr/bin/env python3
"""Run the gateway and two CAN nodes and inspect their hq/v1 publications."""

import argparse
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import urlparse

SITE = "site1"
ROOM = "room1"
DEVICES = {
    "gw1": "er_gateway",
    "node-00000001": "er_multi_io",
    "node-00000002": "er_multi_io",
}
LEAVES = ("meta", "availability", "state")


class Subscription:
    def __init__(self, broker_url: str, log_path: Path):
        parsed = urlparse(broker_url)
        if parsed.scheme != "mqtt" or parsed.hostname is None:
            raise ValueError(f"unsupported broker URL: {broker_url}")
        self.log = log_path.open("w", encoding="utf-8")
        self.process = subprocess.Popen(
            [
                "mosquitto_sub",
                "-h",
                parsed.hostname,
                "-p",
                str(parsed.port or 1883),
                "-t",
                "hq/v1/#",
                "-v",
            ],
            stdout=subprocess.PIPE,
            stderr=self.log,
            text=True,
            bufsize=1,
        )
        self.lines: queue.Queue[str] = queue.Queue()
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self) -> None:
        assert self.process.stdout is not None
        for line in self.process.stdout:
            self.lines.put(line.rstrip("\n"))

    def stop(self) -> None:
        stop_process(self.process)
        self.log.close()


def stop_process(process: subprocess.Popen) -> None:
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=3)


def expected_topics() -> set[str]:
    return {
        f"hq/v1/{SITE}/{device}/{leaf}"
        for device in DEVICES
        for leaf in LEAVES
    }


def collect(
    subscription: Subscription,
    deadline: float,
    processes: list[subprocess.Popen],
) -> dict[str, str]:
    expected = expected_topics()
    messages: dict[str, str] = {}
    while not expected.issubset(messages):
        if time.monotonic() >= deadline:
            missing = sorted(expected - messages.keys())
            raise TimeoutError(f"missing publications: {missing}")
        for process in processes:
            if process.poll() is not None:
                raise RuntimeError(
                    f"device process exited early with status {process.returncode}"
                )
        try:
            line = subscription.lines.get(timeout=0.2)
        except queue.Empty:
            continue
        if not line:
            continue
        try:
            topic, payload = line.split(" ", 1)
        except ValueError as exc:
            raise RuntimeError(f"malformed mosquitto_sub output: {line!r}") from exc
        messages[topic] = payload
    return messages


def validate(messages: dict[str, str]) -> None:
    for device, device_type in DEVICES.items():
        prefix = f"hq/v1/{SITE}/{device}"
        meta = json.loads(messages[f"{prefix}/meta"])
        assert meta["v"] == 1
        assert meta["device_type"] == device_type
        assert isinstance(meta["entities"], list) and meta["entities"]
        if device == "gw1":
            assert "via" not in meta
        else:
            assert meta["via"] == "gw1"
        assert messages[f"{prefix}/availability"] == "online"
        state = json.loads(messages[f"{prefix}/state"])
        assert state["v"] == 1
        assert isinstance(state["entities"], dict) and state["entities"]
        assert isinstance(state["failsafe"], bool)

    gateway_state = json.loads(messages[f"hq/v1/{SITE}/gw1/state"])
    assert gateway_state["entities"]["rfid"] == {
        "present": True,
        "uid": "01020304",
    }


def start_device(
    binary: Path,
    log_path: Path,
    broker_url: str,
    interface: str,
    extra_env: dict[str, str],
) -> tuple[subprocess.Popen, object]:
    env = os.environ.copy()
    env.update(
        {
            "ER_CAN_IFACE": interface,
            "ER_MQTT_URL": broker_url,
            "ER_SITE": SITE,
            "ER_ROOM": ROOM,
            "ER_RUN_SECONDS": "45",
            "ER_GM_TIMEOUT_MS": "0",
        }
    )
    env.update(extra_env)
    # Every run starts without stored parameters.
    env["ER_STORAGE_IMAGE"] = str(
        Path(tempfile.mkdtemp(prefix="er_broker_")) / "storage.littlefs"
    )
    log = log_path.open("w", encoding="utf-8")
    process = subprocess.Popen(
        [str(binary)],
        stdin=subprocess.DEVNULL,
        stdout=log,
        stderr=subprocess.STDOUT,
        env=env,
    )
    return process, log


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--broker-url", required=True)
    parser.add_argument("--interface", default="vcan0")
    parser.add_argument("--timeout", type=float, default=35.0)
    args = parser.parse_args()

    binary_dir = args.build_dir / "examples" / "bin"
    binaries = [
        binary_dir / "escape_room_gateway",
        binary_dir / "escape_room_node",
    ]
    if not (Path("/sys/class/net") / args.interface).exists():
        print(f"NOT RUN: SocketCAN interface {args.interface} does not exist")
        return 77
    if any(not binary.is_file() or not os.access(binary, os.X_OK) for binary in binaries):
        print("NOT RUN: one or more escape-room executables are missing")
        return 77

    log_dir = args.build_dir / "escape_room_broker"
    log_dir.mkdir(parents=True, exist_ok=True)
    processes: list[subprocess.Popen] = []
    logs: list[object] = []
    subscription = None
    replay = None
    try:
        subscription = Subscription(args.broker_url, log_dir / "subscriber.log")
        time.sleep(0.3)
        if subscription.process.poll() is not None:
            raise RuntimeError("mosquitto_sub could not connect to the broker")

        gateway, log = start_device(
            binaries[0],
            log_dir / "gateway.log",
            args.broker_url,
            args.interface,
            {"ER_DEVICE_ID": "gw1", "ER_RFID_UID": "01020304"},
        )
        processes.append(gateway)
        logs.append(log)
        time.sleep(0.3)
        for node_id in (1, 2):
            node, log = start_device(
                binaries[1],
                log_dir / f"node{node_id}.log",
                args.broker_url,
                args.interface,
                {
                    "ER_NODE_ID": str(node_id),
                    "ER_SERIAL_NUMBER": str(node_id),
                },
            )
            processes.append(node)
            logs.append(log)
            time.sleep(0.2)

        messages = collect(
            subscription, time.monotonic() + args.timeout, processes
        )
        validate(messages)
        subscription.stop()
        subscription = None

        replay = Subscription(args.broker_url, log_dir / "replay.log")
        retained = collect(replay, time.monotonic() + 5.0, processes)
        validate(retained)
        for topic in sorted(expected_topics()):
            print(f"PASS: {topic}")
        print("PASS: all nine meta/availability/state documents are retained")
        return 0
    except (AssertionError, KeyError, ValueError, RuntimeError, TimeoutError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        for log_path in sorted(log_dir.glob("*.log")):
            print(f"--- {log_path} ---", file=sys.stderr)
            print(log_path.read_text(encoding="utf-8")[-4000:], file=sys.stderr)
        return 1
    finally:
        if subscription is not None:
            subscription.stop()
        if replay is not None:
            replay.stop()
        for process in processes:
            stop_process(process)
        for log in logs:
            log.close()


if __name__ == "__main__":
    sys.exit(main())
