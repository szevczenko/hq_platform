"""Entity type contracts: loading, schema validation and the in-memory model.

An entity type contract is one YAML document in ``contracts/entities/``. It
defines what a device entity of that type has: its state fields, its events,
its commands and its configuration parameters. Device contracts reference an
entity type by identifier, so a function is described once instead of once per
device model.

Validation follows the device contract (``contract.py``):

1. the document is checked against ``contracts/entities/schema.json``
   (JSON Schema 2020-12), which covers the shape and the value domains;
2. the semantic rules the schema cannot express are checked on the parsed
   model: the type identifier matches the file name, identifiers are unique in
   their scope, a default value matches the declared type and lies inside
   ``min``/``max``, ``min`` is not greater than ``max``, enum values are
   distinct, ``required`` is only used on command parameters and the data
   fields of an event are unique and valid value fields.

Every problem is reported as a :class:`contract.ContractError` whose message
lists all findings of the document.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field as dataclass_field
from pathlib import Path
from typing import Any, Mapping

import contract

ContractError = contract.ContractError
EntityTypeError = ContractError

ENTITIES_DIR = contract.CONTRACTS_DIR / "entities"
ENTITY_SCHEMA_PATH = ENTITIES_DIR / "schema.json"
ENTITY_TYPES_DIR = ENTITIES_DIR


@dataclass(frozen=True)
class Event:
    """One event of an entity type."""

    id: str
    description: str = ""
    data: tuple[contract.ValueField, ...] = ()


@dataclass(frozen=True)
class EntityType:
    """A validated entity type contract."""

    schema_version: int
    id: str
    name: str
    description: str
    state: tuple[contract.ValueField, ...] = ()
    events: tuple[Event, ...] = ()
    commands: tuple[contract.Command, ...] = ()
    parameters: tuple[contract.ValueField, ...] = ()
    source: Path | None = dataclass_field(default=None, compare=False)
    kind: str = "sensor"
    light: contract.LightMapping | None = None
    document: Mapping[str, Any] | None = dataclass_field(
        default=None, compare=False, repr=False
    )


EntityTypeContract = EntityType


def load_schema(path: Path | None = None) -> dict:
    """Load the entity type JSON Schema."""

    schema_path = Path(path) if path is not None else ENTITY_SCHEMA_PATH
    try:
        return json.loads(schema_path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise ContractError(
            f"{schema_path}: cannot read the entity type schema: {exc}"
        ) from exc
    except json.JSONDecodeError as exc:
        raise ContractError(f"{schema_path}: invalid JSON: {exc}") from exc


def load_entity_type(path: Path) -> EntityType:
    """Load and validate one entity type contract."""

    path = Path(path)
    return parse_entity_type(contract.load_yaml(path), source=path)


def validate_entity_type_document(
    document: Any,
    source: Path | str,
    schema: Mapping[str, Any] | None = None,
) -> list[str]:
    """Return every problem of an entity type document (empty when valid)."""

    errors = contract.schema_errors(document, source, schema or load_schema())
    if errors:
        return errors
    return _semantic_errors(document, Path(source))


def parse_entity_type(document: Any, source: Path | str) -> EntityType:
    """Validate ``document`` and build the :class:`EntityType` model."""

    errors = validate_entity_type_document(document, source)
    if errors:
        raise ContractError("\n".join(errors))
    return _build_entity_type(document, Path(source))


def _semantic_errors(document: Mapping[str, Any], source: Path) -> list[str]:
    errors: list[str] = []

    declared = document["type"]
    if declared["id"] != source.stem:
        errors.append(
            f"{source}: type.id is '{declared['id']}' but the file name is "
            f"'{source.stem}.yaml'; the identifier must match the file name"
        )

    errors.extend(
        contract._unique_ids(
            [item["id"] for item in document["state"]], source, "state field"
        )
    )
    errors.extend(
        contract._unique_ids(
            [_event_id(event) for event in document["events"]], source, "event"
        )
    )
    errors.extend(
        contract._unique_ids(
            [command["id"] for command in document["commands"]], source, "command"
        )
    )
    for command in document["commands"]:
        if command["id"] == contract.CONFIGURE_COMMAND_ID:
            errors.append(
                f"{source}: duplicate command identifier '{command['id']}': "
                f"every device has an implicit device-level "
                f"'{command['id']}' command"
            )
    errors.extend(
        contract._unique_ids(
            [param["id"] for param in document["parameters"]], source, "parameter"
        )
    )

    for item in document["state"]:
        errors.extend(
            contract._field_errors(
                item,
                f"{source}: state '{item['id']}'",
                allow_required=False,
            )
        )

    for event in document["events"]:
        if isinstance(event, str):
            continue
        where = f"{source}: event '{event['id']}'"
        errors.extend(
            contract._unique_ids(
                [field["id"] for field in event.get("data", [])],
                where,
                "data field",
            )
        )
        for field in event.get("data", []):
            errors.extend(
                contract._field_errors(
                    field, f"{where} data '{field['id']}'", allow_required=False
                )
            )

    for command in document["commands"]:
        where = f"{source}: command '{command['id']}'"
        errors.extend(
            contract._unique_ids(
                [item["id"] for item in command.get("params", [])],
                where,
                "parameter",
            )
        )
        for item in command.get("params", []):
            errors.extend(
                contract._field_errors(
                    item, f"{where} param '{item['id']}'", allow_required=True
                )
            )

    for param in document["parameters"]:
        errors.extend(
            contract._field_errors(
                param,
                f"{source}: parameter '{param['id']}'",
                allow_required=False,
            )
        )

    if document.get("integration") is not None:
        errors.extend(
            contract._integration_errors(
                {
                    "state": document["state"],
                    "integration": document["integration"],
                },
                [],
                f"{source}: entity type '{declared['id']}'",
                check_commands=False,
            )
        )

    return errors


def _event_id(event: Any) -> str:
    return event if isinstance(event, str) else event["id"]


def _build_event(event: Any) -> Event:
    if isinstance(event, str):
        return Event(id=event)
    return Event(
        id=event["id"],
        description=event.get("description", ""),
        data=tuple(contract._build_field(item) for item in event.get("data", [])),
    )


def _build_entity_type(document: Mapping[str, Any], source: Path) -> EntityType:
    declared = document["type"]
    return EntityType(
        schema_version=document["schema_version"],
        id=declared["id"],
        name=declared["name"],
        description=declared.get("description", ""),
        kind=declared.get("kind") or document.get("kind") or "sensor",
        state=tuple(contract._build_field(item) for item in document["state"]),
        events=tuple(_build_event(event) for event in document["events"]),
        commands=tuple(
            contract.Command(
                id=command["id"],
                description=command["description"],
                params=tuple(
                    contract._build_field(item) for item in command.get("params", [])
                ),
            )
            for command in document["commands"]
        ),
        parameters=tuple(
            contract._build_field(item) for item in document["parameters"]
        ),
        light=contract._build_light(document.get("integration")),
        document=document,
        source=source,
    )
