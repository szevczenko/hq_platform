#!/usr/bin/env python3
"""Generate C headers from the hq_platform contracts.

Usage:

    python tools/codegen/generate.py contracts/devices/puzzle_rfid.yaml --out build/gen

The device descriptor (``contracts/devices/<id>.yaml``) and the MQTT contract
(``contracts/mqtt.asyncapi.yaml``) are validated first; a document that does not
match its schema produces no output and a non-zero exit status.

Two headers are written to the output directory:

    hq_mqtt_topics.h            topic identifiers and the topic table
    hq_contract_<id>.h          device identifiers and the metadata skeleton

The output directory is a build directory (``build/gen`` by default in the CMake
build); generated files are never committed to the repository. The format of
the contracts is documented in ``docs/CONTRACTS.md``.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import asyncapi
import cheader
import contract


def _parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="generate.py",
        description="Generate C headers from the hq_platform contracts.",
    )
    parser.add_argument(
        "devices",
        metavar="DEVICE.yaml",
        nargs="+",
        type=Path,
        help="device contract to generate a header for",
    )
    parser.add_argument(
        "--out",
        metavar="DIR",
        type=Path,
        required=True,
        help="output directory for the generated headers (a build directory)",
    )
    parser.add_argument(
        "--asyncapi",
        metavar="PATH",
        type=Path,
        default=None,
        help="MQTT contract (default: contracts/mqtt.asyncapi.yaml)",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(argv)
    mqtt_path = args.asyncapi if args.asyncapi is not None else contract.MQTT_CONTRACT_PATH

    try:
        mqtt = asyncapi.load_mqtt_contract(mqtt_path)
        devices = [(path, contract.load_device(path)) for path in args.devices]
    except contract.ContractError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    out_dir: Path = args.out
    out_dir.mkdir(parents=True, exist_ok=True)

    written = []
    topics_path = out_dir / cheader.topics_header_name()
    topics_path.write_text(cheader.render_topics_header(mqtt, mqtt_path), encoding="utf-8")
    written.append(topics_path)

    for path, device in devices:
        header_path = out_dir / cheader.device_header_name(device)
        header_path.write_text(
            cheader.render_device_header(device, mqtt, path, mqtt_path), encoding="utf-8"
        )
        written.append(header_path)

    for path in written:
        print(path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
