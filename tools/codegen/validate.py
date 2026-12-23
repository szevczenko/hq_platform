#!/usr/bin/env python3
"""Validate every contract in ``contracts/`` (the CI schema gate).

Usage:

    python tools/codegen/validate.py [--contracts DIR]

Every device descriptor is checked against ``contracts/devices/schema.json``
plus the semantic rules of :mod:`contract`, every entity type against
``contracts/entities/schema.json`` plus the semantic rules of :mod:`entity_type`,
and the MQTT contract is checked against the structure rules of :mod:`asyncapi`
(including the core topic set of contract v1). Nothing is generated: the command
only reports, so it can run in CI before any build.

Exit status: 0 when every contract is valid, 1 otherwise.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import asyncapi
import catalog
import contract
import entity_type


def _parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="validate.py",
        description="Validate the device and MQTT contracts in contracts/.",
    )
    parser.add_argument(
        "--contracts",
        metavar="DIR",
        type=Path,
        default=contract.CONTRACTS_DIR,
        help="contracts directory (default: <repo>/contracts)",
    )
    parser.add_argument(
        "--entities-dir",
        metavar="DIR",
        dest="entities_dirs",
        action="append",
        type=Path,
        default=[],
        help="extra directory of entity type contracts (repeatable)",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(argv)
    contracts_dir: Path = args.contracts
    devices_dir = contracts_dir / "devices"
    entities_dir = contract.entities_dir_of(devices_dir)
    mqtt_path = contracts_dir / "mqtt.asyncapi.yaml"

    # Same search order as the generator (contract._entity_type_dirs): the
    # explicit directories shadow the one of the contracts tree, and the
    # repository contracts/entities/ is the fallback of both, so a document
    # validated here resolves the types the generated header embeds.
    entity_dirs: list[Path] = []
    for directory in (*args.entities_dirs, entities_dir, contract.ENTITIES_DIR):
        path = Path(directory)
        if path not in entity_dirs:
            entity_dirs.append(path)

    errors: list[str] = []
    mqtt = None
    try:
        mqtt = asyncapi.load_mqtt_contract(mqtt_path)
    except contract.ContractError as exc:
        errors.append(str(exc))

    device_paths = sorted(devices_dir.glob("*.yaml"))
    if not device_paths:
        errors.append(f"{devices_dir}: no device contract found")
    for path in device_paths:
        try:
            contract.load_device(path, entities_dirs=entity_dirs)
        except contract.ContractError as exc:
            errors.append(str(exc))

    entity_paths: list[Path] = []
    profile_paths: list[Path] = []
    for directory in entity_dirs:
        for path in sorted(Path(directory).glob("*.yaml")):
            if path.name == catalog.PROFILES_FILENAME:
                if path not in profile_paths:
                    profile_paths.append(path)
            elif path not in entity_paths:
                entity_paths.append(path)
    if not entity_paths:
        errors.append(f"{entities_dir}: no entity type contract found")
    loaded_types: dict[str, entity_type.EntityType] = {}
    for path in entity_paths:
        try:
            loaded_types.setdefault(path.stem, entity_type.load_entity_type(path))
        except contract.ContractError as exc:
            errors.append(str(exc))
    for path in profile_paths:
        try:
            catalog.load_profiles(path, loaded_types)
        except contract.ContractError as exc:
            errors.append(str(exc))

    if errors:
        for message in errors:
            print(f"error: {message}", file=sys.stderr)
        return 1

    print(
        f"ok: {len(device_paths)} device contract(s), "
        f"{len(entity_paths)} entity type(s), "
        f"{len(profile_paths)} profile document(s), "
        f"{len(mqtt.topics) if mqtt is not None else 0} MQTT topic(s)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
