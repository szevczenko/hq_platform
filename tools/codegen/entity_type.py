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
   distinct and ``required`` is only used on command parameters.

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
class EntityType:
    """A validated entity type contract."""

    schema_version: int
    id: str
    name: str
    description: str
    state: tuple[contract.ValueField, ...] = ()
    events: tuple[str, ...] = ()
    commands: tuple[contract.Command, ...] = ()
    parameters: tuple[contract.ValueField, ...] = ()
    source: Path | None = dataclass_field(default=None, compare=False)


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
    errors.extend(contract._unique_ids(list(document["events"]), source, "event"))
    errors.extend(
        contract._unique_ids(
            [command["id"] for command in document["commands"]], source, "command"
        )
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

    return errors


def _build_entity_type(document: Mapping[str, Any], source: Path) -> EntityType:
    declared = document["type"]
    return EntityType(
        schema_version=document["schema_version"],
        id=declared["id"],
        name=declared["name"],
        description=declared.get("description", ""),
        state=tuple(contract._build_field(item) for item in document["state"]),
        events=tuple(document["events"]),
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
        source=source,
    )
