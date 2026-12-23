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
from typing import Sequence

import asyncapi
import catalog
import cheader
import contract


def _parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="generate.py",
        description="Generate C headers and the Node-RED catalogue from the "
        "hq_platform contracts.",
    )
    parser.add_argument(
        "devices",
        metavar="DEVICE.yaml",
        nargs="*",
        type=Path,
        default=[],
        help="device contract to generate a header for",
    )
    parser.add_argument(
        "--out",
        metavar="DIR",
        type=Path,
        default=None,
        help="output directory for the generated headers (a build directory)",
    )
    parser.add_argument(
        "--catalog",
        metavar="FILE",
        type=Path,
        default=None,
        help="write the Node-RED catalogue JSON to FILE",
    )
    parser.add_argument(
        "--asyncapi",
        metavar="PATH",
        type=Path,
        default=None,
        help="MQTT contract (default: contracts/mqtt.asyncapi.yaml)",
    )
    parser.add_argument(
        "--entities-dir",
        metavar="DIR",
        dest="entities_dirs",
        action="append",
        type=Path,
        default=[],
        help="extra directory of entity type contracts (repeatable; the "
        "entities/ directory of the device's contract tree and "
        "contracts/entities/ are searched as well)",
    )
    return parser.parse_args(argv)


def _entity_search_dirs(device: Path, extra_dirs: Sequence[Path]) -> list[Path]:
    """Entity type search path of one device: extra directories, then its tree.

    A device that lives in a ``<tree>/devices/`` directory resolves its types
    from ``<tree>/entities/`` first, so generation and validation read the same
    definition of a type that exists in more than one tree. The path is built
    per device, so a type redefined by one tree never shadows the definition
    of another tree for a device that lives there. The repository
    ``contracts/entities/`` remains the fallback (see
    ``contract._entity_type_dirs``).
    """

    dirs: list[Path] = list(extra_dirs)
    if device.parent.name == "devices":
        tree_dir = contract.entities_dir_of(device.parent)
        if tree_dir.is_dir() and tree_dir not in dirs:
            dirs.append(tree_dir)
    return dirs


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(argv)
    if not args.devices and args.catalog is None:
        print("error: give at least one DEVICE.yaml or --catalog FILE", file=sys.stderr)
        return 2
    if args.devices and args.out is None:
        print("error: --out DIR is required to generate device headers", file=sys.stderr)
        return 2

    mqtt_path = args.asyncapi if args.asyncapi is not None else contract.MQTT_CONTRACT_PATH
    catalog_dirs: list[Path] = list(args.entities_dirs)
    for path in args.devices:
        if path.parent.name == "devices":
            tree_dir = contract.entities_dir_of(path.parent)
            if tree_dir.is_dir() and tree_dir not in catalog_dirs:
                catalog_dirs.append(tree_dir)

    try:
        mqtt = asyncapi.load_mqtt_contract(mqtt_path) if args.devices else None
        devices = [
            (
                path,
                contract.load_device(
                    path, entities_dirs=_entity_search_dirs(path, args.entities_dirs)
                ),
            )
            for path in args.devices
        ]
        catalog_document = (
            catalog.build_catalog(catalog_dirs) if args.catalog is not None else None
        )
    except contract.ContractError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    written: list[Path] = []
    if args.devices:
        out_dir: Path = args.out
        out_dir.mkdir(parents=True, exist_ok=True)
        topics_path = out_dir / cheader.topics_header_name()
        topics_path.write_text(
            cheader.render_topics_header(mqtt, mqtt_path), encoding="utf-8"
        )
        written.append(topics_path)
        for path, device in devices:
            header_path = out_dir / cheader.device_header_name(device)
            header_path.write_text(
                cheader.render_device_header(device, mqtt, path, mqtt_path),
                encoding="utf-8",
            )
            written.append(header_path)

    if args.catalog is not None:
        written.append(
            catalog.write_catalog_document(args.catalog, catalog_document)
        )

    for path in written:
        print(path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
