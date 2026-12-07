#!/usr/bin/env python3
"""Broker test for the smart_home_button example (POSIX).

The test drives the example non-interactively and proves, against a real MQTT
broker, that the button state is published through the ThingsBoard
integration:

  1. it connects to the broker and subscribes to the ThingsBoard telemetry
     topic (``v1/devices/me/telemetry``),
  2. it runs the example with a simulated button press and a bounded run
     time,
  3. it decodes the telemetry documents the example published and asserts that
     at least one of them carries the button state (``button`` object with a
     ``press_count`` that advanced past the initial publication).

The broker location is taken from ``HQ_SMART_HOME_BROKER_URL`` (default
``mqtt://127.0.0.1:1883``). When no broker is reachable the test reports SKIP
and exits 0: a broker is external infrastructure ("if available") and must
never turn a missing service into a passing result *or* into a spurious
failure. A broker that is reachable but does not receive the publication is a
real failure.

Only the Python standard library is used: the small MQTT 3.1.1 client below
handles CONNECT, SUBSCRIBE, PUBLISH and the keep-alive free short session the
test needs.
"""

import json
import os
import socket
import struct
import subprocess
import sys
import time

TELEMETRY_TOPIC = "v1/devices/me/telemetry"
DEFAULT_BROKER_URL = "mqtt://127.0.0.1:1883"

RUN_MS = 8000
PRESS_AFTER_MS = 1200
NETWORK_UP_MS = 200
CONNECT_TIMEOUT_S = 2.0
COLLECT_TIMEOUT_S = 20.0


def parse_broker_url(url):
    """Return (host, port) from mqtt://host:port or host:port."""
    if "://" in url:
        _, url = url.split("://", 1)
    if "/" in url:
        url = url.split("/", 1)[0]
    if "@" in url:
        url = url.rsplit("@", 1)[1]
    if ":" in url:
        host, port = url.rsplit(":", 1)
        return host, int(port)
    return url, 1883


def encode_remaining_length(length):
    encoded = bytearray()
    while True:
        byte = length % 128
        length //= 128
        if length:
            byte |= 0x80
        encoded.append(byte)
        if not length:
            return bytes(encoded)


def recv_exact(sock, count):
    buffer = b""
    while len(buffer) < count:
        chunk = sock.recv(count - len(buffer))
        if not chunk:
            return None
        buffer += chunk
    return buffer


def read_packet(sock):
    """Read one MQTT control packet; returns (type, flags, body) or None."""
    header = recv_exact(sock, 1)
    if header is None:
        return None
    multiplier = 1
    length = 0
    for _ in range(4):
        encoded = recv_exact(sock, 1)
        if encoded is None:
            return None
        byte = encoded[0]
        length += (byte & 0x7F) * multiplier
        if not byte & 0x80:
            break
        multiplier *= 128
    else:
        raise RuntimeError("malformed MQTT remaining length")
    body = recv_exact(sock, length) if length else b""
    if body is None:
        return None
    return header[0] >> 4, header[0] & 0x0F, body


def mqtt_connect(sock, client_id):
    payload = struct.pack("!H", len(client_id)) + client_id.encode("utf-8")
    variable_header = b"\x00\x04MQTT\x04\x02\x00\x3c"  # MQTT 3.1.1, clean, 60 s
    body = variable_header + payload
    sock.sendall(b"\x10" + encode_remaining_length(len(body)) + body)

    packet = read_packet(sock)
    if packet is None:
        return False
    packet_type, _, body = packet
    if packet_type != 2 or len(body) < 2:  # CONNACK
        return False
    return body[1] == 0  # session-present flag + return code


def mqtt_subscribe(sock, topic, packet_id=1):
    body = struct.pack("!H", packet_id)
    body += struct.pack("!H", len(topic)) + topic.encode("utf-8")
    body += b"\x00"  # QoS 0
    sock.sendall(b"\x82" + encode_remaining_length(len(body)) + body)

    packet = read_packet(sock)
    if packet is None:
        return False
    packet_type, _, _ = packet
    return packet_type == 9  # SUBACK


def collect_publishes(sock, deadline):
    """Collect (topic, payload bytes) PUBLISH packets until the deadline."""
    messages = []
    while time.time() < deadline:
        remaining = deadline - time.time()
        sock.settimeout(min(remaining, 1.0))
        try:
            packet = read_packet(sock)
        except socket.timeout:
            continue
        except OSError:
            break
        if packet is None:
            break
        packet_type, flags, body = packet
        if packet_type != 3:  # PUBLISH
            continue
        if len(body) < 2:
            continue
        topic_length = struct.unpack("!H", body[0:2])[0]
        if len(body) < 2 + topic_length:
            continue
        topic = body[2 : 2 + topic_length].decode("utf-8", "replace")
        offset = 2 + topic_length
        qos = (flags >> 1) & 0x03
        if qos > 0:
            if len(body) < offset + 2:
                continue
            packet_id = body[offset : offset + 2]
            offset += 2
            sock.sendall(b"\x40\x02" + packet_id)  # PUBACK
        messages.append((topic, body[offset:]))
    return messages


def button_states(messages):
    """Decode the published telemetry documents carrying a button state."""
    states = []
    for topic, payload in messages:
        if topic != TELEMETRY_TOPIC:
            continue
        try:
            document = json.loads(payload.decode("utf-8", "replace"))
        except json.JSONDecodeError:
            continue
        button = document.get("button")
        if isinstance(button, dict) and "press_count" in button:
            states.append(button)
    return states


def main():
    if len(sys.argv) != 2:
        print("usage: smart_home_button_broker_test.py <smart_home_button>")
        return 2

    program = sys.argv[1]
    broker_url = os.environ.get(
        "HQ_SMART_HOME_BROKER_URL", DEFAULT_BROKER_URL
    )
    host, port = parse_broker_url(broker_url)

    try:
        sock = socket.create_connection((host, port), CONNECT_TIMEOUT_S)
    except OSError as error:
        print(
            "SKIP: no MQTT broker at %s:%s (%s); "
            "the button publication was not verified against a broker"
            % (host, port, error)
        )
        return 0

    try:
        sock.settimeout(CONNECT_TIMEOUT_S)
        # A client id distinct from the device id: the example uses the access
        # token as its MQTT client id, and a duplicate id would make the broker
        # drop this subscription ("session taken over").
        if not mqtt_connect(sock, "smart_home_button_test_subscriber"):
            print("FAIL: broker rejected the MQTT CONNECT")
            return 1
        if not mqtt_subscribe(sock, TELEMETRY_TOPIC):
            print("FAIL: broker rejected the MQTT SUBSCRIBE")
            return 1

        environment = dict(os.environ)
        environment.update(
            {
                "HQ_SMART_HOME_BROKER_URL": broker_url,
                "HQ_SMART_HOME_ACCESS_TOKEN": "smart_home_button_test",
                "HQ_SMART_HOME_RUN_MS": str(RUN_MS),
                "HQ_SMART_HOME_PRESS_AFTER_MS": str(PRESS_AFTER_MS),
                "HQ_SMART_HOME_NETWORK_UP_MS": str(NETWORK_UP_MS),
            }
        )

        process = subprocess.Popen(
            [program],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=environment,
        )

        deadline = time.time() + COLLECT_TIMEOUT_S
        messages = []
        while time.time() < deadline:
            messages.extend(collect_publishes(sock, min(deadline, time.time() + 1.0)))
            if process.poll() is not None:
                messages.extend(
                    collect_publishes(sock, min(deadline, time.time() + 1.0))
                )
                break

        try:
            output, _ = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            output, _ = process.communicate()

        print("---- smart_home_button output ----")
        print(output)
        print("----------------------------------")

        if process.returncode != 0:
            print("FAIL: example exited with code %d" % process.returncode)
            return 1

        states = button_states(messages)
        if not states:
            print(
                "FAIL: no button state was published on %s (received %d "
                "messages)" % (TELEMETRY_TOPIC, len(messages))
            )
            return 1

        if not any(int(state.get("press_count", 0)) > 0 for state in states):
            print(
                "FAIL: button state was published but no press was reported "
                "(%r)" % (states,)
            )
            return 1

        print(
            "PASS: button state published on %s (%d button states, %d "
            "messages)" % (TELEMETRY_TOPIC, len(states), len(messages))
        )
        return 0
    finally:
        try:
            sock.close()
        except OSError:
            pass


if __name__ == "__main__":
    sys.exit(main())
