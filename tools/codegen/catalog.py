"""Node-RED catalogue and presentation profiles.

The catalogue is the JSON document Node-RED loads to understand the entity
types of the platform without a firmware change: every entity type contract
of the entity directories plus the presentation profiles of
``contracts/entities/profiles.yaml``.

Profile documents and the generated catalogue are validated against
``contracts/catalog.schema.json``. The semantic rules the schema cannot express
are checked as well: a profile applies to an existing entity type, every
command alias names an existing command and parameter of that type, fixes only
values the parameter accepts and leaves no required parameter unsupplied, and
every event alias names an existing event.

The format is documented in ``docs/CONTRACTS.md``.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Mapping, Sequence

import contract
import entity_type

CATALOG_VERSION = 1
PROFILES_FILENAME = "profiles.yaml"
PROFILES_PATH = contract.ENTITIES_DIR / PROFILES_FILENAME
CATALOG_SCHEMA_PATH = contract.CONTRACTS_DIR / "catalog.schema.json"

ContractError = contract.ContractError


# --------------------------------------------------------------------------
# Schema and validation
# --------------------------------------------------------------------------


def load_catalog_schema(path: Path | None = None) -> dict:
    """Load the catalogue JSON Schema."""

    schema_path = Path(path) if path is not None else CATALOG_SCHEMA_PATH
    try:
        return json.loads(schema_path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise ContractError(
            f"{schema_path}: cannot read the catalogue schema: {exc}"
        ) from exc
    except json.JSONDecodeError as exc:
        raise ContractError(f"{schema_path}: invalid JSON: {exc}") from exc


def validate_profiles_document(
    document: Any,
    source: Path | str,
    entity_types: Mapping[str, entity_type.EntityType] | None = None,
    schema: Mapping[str, Any] | None = None,
) -> list[str]:
    """Return every problem of a ``profiles.yaml`` document (empty when valid)."""

    active = schema if schema is not None else load_catalog_schema()
    profile_schema = {
        "$schema": active.get("$schema", "https://json-schema.org/draft/2020-12/schema"),
        "$defs": active.get("$defs", {}),
        "$ref": "#/$defs/profiles_document",
    }
    errors = contract.schema_errors(document, source, profile_schema)
    if errors:
        return errors
    return _profile_semantic_errors(document, Path(source), entity_types)


def validate_catalog_document(
    document: Any,
    source: Path | str,
    schema: Mapping[str, Any] | None = None,
) -> list[str]:
    """Return every problem of a generated catalogue (empty when valid)."""

    errors = contract.schema_errors(
        document, source, schema if schema is not None else load_catalog_schema()
    )
    if errors:
        return errors

    entity_types = document["entity_types"]
    for type_id, entity_document in entity_types.items():
        declared_id = entity_document["type"]["id"]
        if declared_id != type_id:
            errors.append(
                f"{source}: entity type key '{type_id}' does not match "
                f"type.id '{declared_id}'"
            )

    for profile_id, profile in document["profiles"].items():
        if profile["type"] not in entity_types:
            errors.append(
                f"{source}: profile '{profile_id}' applies to unknown entity "
                f"type '{profile['type']}'"
            )
    return errors


def _profile_semantic_errors(
    document: Mapping[str, Any],
    source: Path,
    entity_types: Mapping[str, entity_type.EntityType] | None,
) -> list[str]:
    errors: list[str] = []
    profiles = document.get("profiles")
    if not isinstance(profiles, Mapping):
        return errors

    for profile_id, profile in profiles.items():
        where = f"{source}: profile '{profile_id}'"
        type_id = profile.get("type")
        model = None
        if entity_types is not None:
            model = entity_types.get(type_id)
            if model is None:
                errors.append(
                    f"{where}: applies to unknown entity type '{type_id}'"
                )
                continue

        commands = profile.get("commands", {})
        if isinstance(commands, Mapping):
            for alias, target in commands.items():
                command_id = target.get("command") if isinstance(target, Mapping) else None
                if not isinstance(command_id, str):
                    continue
                if model is not None:
                    command = next(
                        (item for item in model.commands if item.id == command_id),
                        None,
                    )
                    if command is None:
                        errors.append(
                            f"{where}: command alias '{alias}' references "
                            f"unknown command '{command_id}' of type '{type_id}'"
                        )
                        continue
                    errors.extend(
                        _alias_param_errors(
                            target, command, f"{where}: command alias '{alias}'"
                        )
                    )

        events = profile.get("events", {})
        if isinstance(events, Mapping) and model is not None:
            known_events = {event.id for event in model.events}
            for alias, target in events.items():
                event_id = (
                    target.get("event")
                    if isinstance(target, Mapping)
                    else target
                )
                if event_id not in known_events:
                    errors.append(
                        f"{where}: event alias '{alias}' references unknown "
                        f"event '{event_id}' of type '{type_id}'"
                    )

        failsafe = profile.get("failsafe")
        if failsafe is not None and model is not None:
            parameter = next(
                (item for item in model.parameters if item.id == "failsafe"), None
            )
            if parameter is None:
                errors.append(
                    f"{where}: entity type '{type_id}' has no failsafe parameter"
                )
            elif parameter.values and failsafe not in parameter.values:
                errors.append(
                    f"{where}: failsafe '{failsafe}' is not one of "
                    f"{list(parameter.values)}"
                )
    return errors


def _alias_param_errors(
    target: Mapping[str, Any], command: contract.Command, where: str
) -> list[str]:
    """Check the parameters of one command alias against its command."""

    errors: list[str] = []
    known = {param.id: param for param in command.params}
    fixed = target.get("params", {})
    from_caller = target.get("from_caller", [])

    for name in [*fixed, *from_caller]:
        if name not in known:
            errors.append(
                f"{where}: unknown parameter '{name}' of command '{command.id}'"
            )
    for name, value in fixed.items():
        if name in known:
            errors.extend(
                contract.value_errors(
                    known[name], value, f"{where}: parameter '{name}'"
                )
            )
    for name in from_caller:
        if name in fixed:
            errors.append(
                f"{where}: parameter '{name}' is both fixed and supplied by the caller"
            )
    for param in command.params:
        if param.required and param.id not in fixed and param.id not in from_caller:
            errors.append(
                f"{where}: required parameter '{param.id}' of command "
                f"'{command.id}' is neither fixed in 'params' nor listed in "
                "'from_caller'"
            )
    return errors


# --------------------------------------------------------------------------
# Loading
# --------------------------------------------------------------------------


def load_profiles(
    path: Path | None = None,
    entity_types: Mapping[str, entity_type.EntityType] | None = None,
) -> dict[str, dict]:
    """Load and validate one profiles document, keyed by profile identifier."""

    profile_path = Path(path) if path is not None else PROFILES_PATH
    document = contract.load_yaml(profile_path)
    errors = validate_profiles_document(document, profile_path, entity_types)
    if errors:
        raise ContractError("\n".join(errors))
    return dict(document["profiles"])


def _entity_type_dirs(entities_dirs: Sequence[Path] | Path | None) -> list[Path]:
    dirs: list[Path] = []
    if entities_dirs is not None:
        values = (
            [entities_dirs]
            if isinstance(entities_dirs, (str, Path))
            else list(entities_dirs)
        )
        for directory in values:
            path = Path(directory)
            if path not in dirs:
                dirs.append(path)
    if contract.ENTITIES_DIR not in dirs:
        dirs.append(contract.ENTITIES_DIR)
    return dirs


def collect_entity_types(
    entities_dirs: Sequence[Path] | Path | None = None,
) -> dict[str, entity_type.EntityType]:
    """Load every entity type of the search path, first definition wins."""

    types: dict[str, entity_type.EntityType] = {}
    for directory in _entity_type_dirs(entities_dirs):
        for path in sorted(Path(directory).glob("*.yaml")):
            if path.name == PROFILES_FILENAME:
                continue
            declared = entity_type.load_entity_type(path)
            types.setdefault(declared.id, declared)
    return types


def collect_profiles(
    entities_dirs: Sequence[Path] | Path | None = None,
    entity_types: Mapping[str, entity_type.EntityType] | None = None,
) -> dict[str, dict]:
    """Load every profiles document of the search path, first definition wins."""

    profiles: dict[str, dict] = {}
    for directory in _entity_type_dirs(entities_dirs):
        path = Path(directory) / PROFILES_FILENAME
        if not path.is_file():
            continue
        for profile_id, profile in load_profiles(path, entity_types).items():
            profiles.setdefault(profile_id, profile)
    return profiles


# --------------------------------------------------------------------------
# Catalogue
# --------------------------------------------------------------------------


def _command_document(command: contract.Command) -> dict:
    """A command in the shape entity type documents declare commands in."""

    document: dict[str, Any] = {"id": command.id, "description": command.description}
    if command.params:
        document["params"] = [
            {"id": param.id, "type": param.type, "required": param.required}
            for param in command.params
        ]
    return document


def build_catalog(entities_dirs: Sequence[Path] | Path | None = None) -> dict:
    """Build the catalogue document from every entity directory."""

    dirs = _entity_type_dirs(entities_dirs)
    types = collect_entity_types(dirs)
    profiles = collect_profiles(dirs, types)
    document = {
        "catalog_version": CATALOG_VERSION,
        "device_commands": [
            _command_document(command) for command in contract.implicit_commands()
        ],
        "entity_types": {
            type_id: declared.document for type_id, declared in types.items()
        },
        "profiles": profiles,
    }
    errors = validate_catalog_document(document, "catalog")
    if errors:
        raise ContractError("\n".join(errors))
    return document


def write_catalog_document(path: Path, document: Mapping[str, Any]) -> Path:
    """Write a validated catalogue document as canonical JSON."""

    errors = validate_catalog_document(document, path)
    if errors:
        raise ContractError("\n".join(errors))
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(
        json.dumps(document, sort_keys=True, indent=2) + "\n", encoding="utf-8"
    )
    return target


def write_catalog(
    path: Path, entities_dirs: Sequence[Path] | Path | None = None
) -> Path:
    """Build and write the catalogue to ``path``."""

    return write_catalog_document(path, build_catalog(entities_dirs))
