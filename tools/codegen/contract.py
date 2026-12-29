"""Device contracts: loading, schema validation and the in-memory model.

A device contract is one YAML document in ``contracts/devices/``. It describes
the externally visible model of a device - its entities (with their state
fields and events), its commands and its configuration parameters - and it is
the source of truth for the generated C header.

Validation happens in two steps:

1. the document is checked against ``contracts/devices/schema.json``
   (JSON Schema 2020-12), which covers the shape and the value domains;
2. the semantic rules the schema cannot express are checked on the parsed
   model: identifiers are unique, a default value matches the declared type and
   lies inside ``min``/``max``, ``required`` is only used on command
   parameters, and the device identifier matches the file name.

Every problem is reported as a :class:`ContractError` whose message lists all
findings of the document, so one run of the generator reports everything that
is wrong instead of only the first error.

The format is documented in ``docs/CONTRACTS.md``.
"""

from __future__ import annotations

import hashlib
import json
from dataclasses import asdict, dataclass, field as dataclass_field, replace
from pathlib import Path
from typing import Any, Mapping, Sequence

import jsonschema
import yaml

REPO_ROOT = Path(__file__).resolve().parents[2]
CONTRACTS_DIR = REPO_ROOT / "contracts"
DEVICES_DIR = CONTRACTS_DIR / "devices"
ENTITIES_DIR = CONTRACTS_DIR / "entities"
DEVICE_SCHEMA_PATH = DEVICES_DIR / "schema.json"
MQTT_CONTRACT_PATH = CONTRACTS_DIR / "mqtt.asyncapi.yaml"
DEVICE_SCHEMA_VERSION = 2

#: Maximum length of a command wire name (HQ_INTEGRATION_COMMAND_NAME_MAX_LEN).
COMMAND_NAME_MAX_LEN = 48
#: Device-level commands every device has; a contract may not declare them.
CONFIGURE_COMMAND_ID = "configure"
GAME_COMMAND_ID = "game"
RESET_COMMAND_ID = "reset"
IMPLICIT_COMMAND_IDS = (CONFIGURE_COMMAND_ID, GAME_COMMAND_ID, RESET_COMMAND_ID)

#: Default of ``canopen.tpdo_event_timer_ms``: the period after which a TPDO is
#: repeated without a change.
DEFAULT_TPDO_EVENT_TIMER_MS = 1000
#: Bytes a stored string holds when the contract sets no ``max_length``; equals
#: HQ_ENTITY_STRING_DEFAULT_MAX_LENGTH of hq_entity.h.
STRING_DEFAULT_MAX_LENGTH = 32

#: COB-ID bases of TPDO1..TPDO4 (CiA 301 predefined connection set).
DEFAULT_TPDO_COB_IDS = (0x180, 0x280, 0x380, 0x480)
#: Commands, by entity type, that move an output (``drives_output``).
OUTPUT_DRIVING_COMMANDS = {"output": ("set", "pulse")}
#: Version of the rules that turn a contract into what goes on the wire. Raise it
#: when the generator changes that output in a way the values hashed by
#: :func:`contract_rev` do not show (PDO layout, encodings, object indices).
CONTRACT_FORMAT_VERSION = 1
#: Largest finite value of the C ``float`` generated for a float field.
FLOAT_MAX = float.fromhex("0x1.fffffep+127")

#: Value range of the C type generated for each integer field type.
INTEGER_RANGES = {"uint": (0, 2**32 - 1), "int": (-(2**31), 2**31 - 1)}


class ContractError(Exception):
    """A contract document is unreadable, invalid or internally inconsistent."""


@dataclass(frozen=True)
class ValueField:
    """One named scalar: a state field, a command parameter or a parameter."""

    id: str
    type: str
    description: str = ""
    unit: str = ""
    values: tuple[str, ...] = ()
    default: Any = None
    has_default: bool = False
    minimum: float | None = None
    maximum: float | None = None
    required: bool = False
    #: Longest string value in bytes, only when the contract sets it.
    max_length: int | None = None


@dataclass(frozen=True)
class Event:
    """One event and the payload fields carried by its data area."""

    id: str
    description: str = ""
    data: tuple[ValueField, ...] = ()


@dataclass(frozen=True)
class CanopenConfig:
    """Optional CANopen identity overrides from the device contract."""

    vendor_id: int = 0
    product_code: int | None = None
    extra_tpdo_cob_ids: tuple[int, ...] = ()
    tpdo_event_timer_ms: int = DEFAULT_TPDO_EVENT_TIMER_MS


@dataclass(frozen=True)
class LightMapping:
    """How an actuator entity is presented as a dimmable light."""

    power: str
    power_command: str
    level: str = ""
    level_command: str = ""


@dataclass(frozen=True)
class Entity:
    """One entity of the device model."""

    id: str
    name: str
    kind: str
    description: str = ""
    state: tuple[ValueField, ...] = ()
    events: tuple[str, ...] = ()
    commands: tuple[Command, ...] = ()
    parameters: tuple[ValueField, ...] = ()
    light: LightMapping | None = None
    type: str = ""
    event_definitions: tuple[Event, ...] = ()


@dataclass(frozen=True)
class Command:
    """One command of the device model."""

    id: str
    description: str
    params: tuple[ValueField, ...] = ()
    entity: str = ""

    @property
    def wire_name(self) -> str:
        """Name of the command on the wire (``<entity>.<command>`` when scoped)."""

        return f"{self.entity}.{self.id}" if self.entity else self.id


@dataclass(frozen=True)
class DeviceContract:
    """A validated device contract."""

    schema_version: int
    id: str
    name: str
    description: str
    profile: str
    entities: tuple[Entity, ...]
    commands: tuple[Command, ...]
    parameters: tuple[ValueField, ...]
    contract_rev: str = ""
    source: Path | None = dataclass_field(default=None, compare=False)
    canopen: CanopenConfig | None = None


# --------------------------------------------------------------------------
# Loading
# --------------------------------------------------------------------------


def load_yaml(path: Path) -> Any:
    """Read one YAML document; raise :class:`ContractError` when it is unusable."""

    path = Path(path)
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise ContractError(f"{path}: cannot read file: {exc}") from exc
    try:
        document = yaml.safe_load(text)
    except yaml.YAMLError as exc:
        raise ContractError(f"{path}: invalid YAML: {exc}") from exc
    if document is None:
        raise ContractError(f"{path}: the document is empty")
    return document


def load_device(
    path: Path,
    entities_dirs: Sequence[Path] | Path | None = None,
    *,
    entities_dir: Sequence[Path] | Path | None = None,
) -> DeviceContract:
    """Load and validate one device contract.

    Entity types are resolved from ``contracts/entities/`` and from the extra
    directories in ``entities_dirs`` (``entities_dir`` is accepted as an alias).
    """

    path = Path(path)
    return parse_device(
        load_yaml(path), source=path, entities_dirs=entities_dirs, entities_dir=entities_dir
    )


def load_schema(path: Path | None = None) -> dict:
    """Load the device contract JSON Schema."""

    schema_path = Path(path) if path is not None else DEVICE_SCHEMA_PATH
    try:
        return json.loads(schema_path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise ContractError(f"{schema_path}: cannot read the device schema: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise ContractError(f"{schema_path}: invalid JSON: {exc}") from exc


def entities_dir_of(devices_dir: Path) -> Path:
    """Directory of the entity types of the contract tree ``devices_dir`` is in."""

    return Path(devices_dir).parent / "entities"


def _entity_type_dirs(
    entities_dirs: Sequence[Path] | Path | None = None,
    entities_dir: Sequence[Path] | Path | None = None,
) -> tuple[Path, ...]:
    """Search path of the entity types: extra directories, then the default."""

    extras: list[Path] = []
    for value in (entities_dirs, entities_dir):
        if value is None:
            continue
        if isinstance(value, (str, Path)):
            candidates = [value]
        else:
            candidates = list(value)
        for candidate in candidates:
            path = Path(candidate)
            if path not in extras:
                extras.append(path)

    dirs: list[Path] = []
    for path in (*extras, ENTITIES_DIR):
        if path not in dirs:
            dirs.append(path)
    return tuple(dirs)


def find_entity_type(
    type_id: str,
    entities_dirs: Sequence[Path] | Path | None = None,
    *,
    entities_dir: Sequence[Path] | Path | None = None,
) -> Path | None:
    """Return the file of ``type_id``, or ``None`` when no directory defines it."""

    for directory in _entity_type_dirs(entities_dirs, entities_dir):
        path = Path(directory) / f"{type_id}.yaml"
        if path.is_file():
            return path
    return None


def load_entity_types(
    entities_dirs: Sequence[Path] | Path | None = None,
    *,
    entities_dir: Sequence[Path] | Path | None = None,
) -> dict[str, Any]:
    """Load every entity type from the search path, keyed by type identifier."""

    import entity_type

    types: dict[str, Any] = {}
    for directory in _entity_type_dirs(entities_dirs, entities_dir):
        for path in sorted(Path(directory).glob("*.yaml")):
            if path.name == "profiles.yaml":
                continue
            declared = entity_type.load_entity_type(path)
            if declared.id not in types:
                types[declared.id] = declared
    return types


def _resolve_entity_types(
    document: Mapping[str, Any],
    source: Path,
    entities_dirs: Sequence[Path] | Path | None = None,
    *,
    entities_dir: Sequence[Path] | Path | None = None,
) -> tuple[dict[str, Any], list[str]]:
    import entity_type

    dirs = _entity_type_dirs(entities_dirs, entities_dir)
    types: dict[str, Any] = {}
    errors: list[str] = []
    for entity in document.get("entities", []):
        type_name = entity.get("type")
        if type_name in types:
            continue
        path = find_entity_type(type_name, dirs)
        if path is None:
            errors.append(
                f"{source}: entity '{entity.get('id')}': unknown entity type "
                f"'{type_name}' (no {type_name}.yaml in the entity directories)"
            )
            continue
        try:
            types[type_name] = entity_type.load_entity_type(path)
        except ContractError as exc:
            errors.extend(str(exc).splitlines())
    return types, errors


# --------------------------------------------------------------------------
# Validation
# --------------------------------------------------------------------------


def schema_errors(document: Any, source: Path | str, schema: Mapping[str, Any] | None = None) -> list[str]:
    """Return the JSON Schema violations of ``document`` as readable messages."""

    active_schema = schema if schema is not None else load_schema()
    validator = jsonschema.Draft202012Validator(active_schema)
    errors = []
    if (
        isinstance(document, Mapping)
        and "schema_version" in document
        and document["schema_version"] != DEVICE_SCHEMA_VERSION
        and str(active_schema.get("$id", "")).endswith("/devices/schema.json")
    ):
        version = document["schema_version"]
        errors.append(
            f"{source}: schema_version {version} is not supported "
            f"(contract version {version} is obsolete; expected "
            f"schema_version {DEVICE_SCHEMA_VERSION})"
        )
    for error in sorted(validator.iter_errors(document), key=lambda item: list(item.absolute_path)):
        where = "/".join(str(part) for part in error.absolute_path)
        location = f"{source}: {where}" if where else f"{source}"
        errors.append(f"{location}: {error.message}")
    return errors


def _validate_device(
    document: Any,
    source: Path | str,
    schema: Mapping[str, Any] | None,
    entities_dirs: Sequence[Path] | Path | None,
    entities_dir: Sequence[Path] | Path | None,
) -> tuple[list[str], dict[str, Any]]:
    if isinstance(document, Mapping) and "schema_version" in document:
        version = document["schema_version"]
        if version != DEVICE_SCHEMA_VERSION:
            return (
                [
                    f"{source}: schema_version {version} is not supported "
                    f"(contract version {version} is obsolete; expected "
                    f"schema_version {DEVICE_SCHEMA_VERSION})"
                ],
                {},
            )
    errors = schema_errors(document, source, schema)
    if errors:
        # The document does not have the declared shape; the semantic checks
        # below would only repeat the same finding with a worse message.
        return errors, {}
    types, type_errors = _resolve_entity_types(
        document, Path(source), entities_dirs, entities_dir=entities_dir
    )
    errors = list(type_errors)
    errors.extend(_semantic_errors(document, Path(source), types))
    return errors, types


def validate_device_document(
    document: Any,
    source: Path | str,
    schema: Mapping[str, Any] | None = None,
    entities_dirs: Sequence[Path] | Path | None = None,
    *,
    entities_dir: Sequence[Path] | Path | None = None,
) -> list[str]:
    """Return every problem of a device contract document (empty when valid)."""

    errors, _ = _validate_device(
        document, source, schema, entities_dirs, entities_dir
    )
    return errors


def parse_device(
    document: Any,
    source: Path | str,
    entities_dirs: Sequence[Path] | Path | None = None,
    *,
    entities_dir: Sequence[Path] | Path | None = None,
) -> DeviceContract:
    """Validate ``document`` and build the :class:`DeviceContract` model."""

    errors, types = _validate_device(
        document, source, None, entities_dirs, entities_dir
    )
    if errors:
        raise ContractError("\n".join(errors))
    return _build_device(document, Path(source), types)


def _semantic_errors(
    document: Mapping[str, Any],
    source: Path,
    entity_types: Mapping[str, Any] | None = None,
) -> list[str]:
    errors: list[str] = []
    entity_types = entity_types or {}

    device = document["device"]
    if device["id"] != source.stem:
        errors.append(
            f"{source}: device.id is '{device['id']}' but the file name is "
            f"'{source.stem}.yaml'; the identifier must match the file name"
        )

    errors.extend(_unique_ids([entity["id"] for entity in document["entities"]], source, "entity"))
    errors.extend(_unique_ids([command["id"] for command in document["commands"]], source, "command"))
    errors.extend(_unique_ids([param["id"] for param in document["parameters"]], source, "parameter"))
    errors.extend(_scope_errors(document, source, entity_types))

    for entity in document["entities"]:
        where = f"{source}: entity '{entity['id']}'"
        declared = entity_types.get(entity.get("type"))
        if declared is None:
            continue
        raw = {
            "state": declared.document.get("state", []) if declared.document else [],
            "integration": declared.document.get("integration") if declared.document else None,
        }
        errors.extend(_integration_errors(raw, document["commands"], where))

    for command in document["commands"]:
        where = f"{source}: command '{command['id']}'"
        errors.extend(_unique_ids([item["id"] for item in command.get("params", [])], where, "parameter"))
        for item in command.get("params", []):
            errors.extend(_field_errors(item, f"{where} param '{item['id']}'", allow_required=True))

    for param in document["parameters"]:
        errors.extend(_field_errors(param, f"{source}: parameter '{param['id']}'", allow_required=False, stored=True))

    return errors


def _c_ident(text: str) -> str:
    """Upper-case C identifier fragment used by the generated header."""

    return "".join(char.upper() if char.isalnum() else "_" for char in text)


def _scope_errors(
    document: Mapping[str, Any],
    source: Path,
    entity_types: Mapping[str, Any],
) -> list[str]:
    """Check command wire names, the implicit device commands and duplicates."""

    errors: list[str] = []
    commands: list[tuple[str, str, str]] = []
    parameters: list[tuple[str, str, str]] = []

    for command in document["commands"]:
        command_id = command["id"]
        where = f"{source}: command '{command_id}'"
        if command_id in IMPLICIT_COMMAND_IDS:
            errors.append(
                f"{where}: duplicate command identifier '{command_id}': "
                f"every device has an implicit device-level "
                f"'{command_id}' command"
            )
        commands.append((command_id, f"CMD_{_c_ident(command_id)}", where))

    for implicit in implicit_commands():
        commands.append(
            (implicit.id, f"CMD_{_c_ident(implicit.id)}", f"{source}: command '{implicit.id}'")
        )

    for param in document["parameters"]:
        param_id = param["id"]
        parameters.append(
            (param_id, f"PARAM_{_c_ident(param_id)}", f"{source}: parameter '{param_id}'")
        )

    for entity in document["entities"]:
        declared = entity_types.get(entity.get("type"))
        if declared is None:
            continue
        entity_id = entity["id"]
        for command in declared.commands:
            wire = f"{entity_id}.{command.id}"
            where = f"{source}: entity '{entity_id}' command '{command.id}'"
            commands.append(
                (wire, f"CMD_{_c_ident(entity_id)}_{_c_ident(command.id)}", where)
            )
        for param in declared.parameters:
            key = f"{entity_id}.{param.id}"
            where = f"{source}: entity '{entity_id}' parameter '{param.id}'"
            parameters.append(
                (key, f"PARAM_{_c_ident(entity_id)}_{_c_ident(param.id)}", where)
            )

    for wire, _symbol, where in commands:
        if len(wire) > COMMAND_NAME_MAX_LEN:
            errors.append(
                f"{where}: wire name '{wire}' is {len(wire)} characters, longer than "
                f"{COMMAND_NAME_MAX_LEN} (HQ_INTEGRATION_COMMAND_NAME_MAX_LEN)"
            )

    errors.extend(_scope_duplicate_errors(commands, "command"))
    errors.extend(_scope_duplicate_errors(parameters, "parameter"))
    return errors


def _scope_duplicate_errors(
    entries: Sequence[tuple[str, str, str]], what: str
) -> list[str]:
    errors: list[str] = []
    seen_names: dict[str, str] = {}
    seen_symbols: dict[str, str] = {}
    for name, symbol, where in entries:
        if name in seen_names:
            errors.append(f"{where}: duplicate {what} name '{name}'")
        else:
            seen_names[name] = where
        if symbol in seen_symbols:
            errors.append(f"{where}: duplicate {what} symbol '{symbol}'")
        else:
            seen_symbols[symbol] = where
    return errors


def _integration_errors(
    entity: Mapping[str, Any],
    commands: Sequence[Mapping[str, Any]],
    where: str,
    *,
    check_commands: bool = True,
) -> list[str]:
    """Check the ``integration`` block of an entity against its own model."""

    light = entity.get("integration")
    if light is None:
        return []
    errors: list[str] = []
    state = {item["id"]: item for item in entity.get("state", [])}
    command_ids = {command["id"] for command in commands}

    power = state.get(light["power"])
    if power is None or power["type"] != "bool":
        errors.append(f"{where}: integration.power '{light['power']}' must be a bool state field")
    if check_commands and light["power_command"] not in command_ids:
        errors.append(f"{where}: integration.power_command '{light['power_command']}' is not a command")

    if ("level" in light) != ("level_command" in light):
        errors.append(f"{where}: integration.level and integration.level_command go together")
    elif "level" in light:
        level = state.get(light["level"])
        if level is None or level["type"] != "uint" or "max" not in level:
            errors.append(
                f"{where}: integration.level '{light['level']}' must be a uint state field with a max"
            )
        elif not 1 <= level["max"] <= 65535 or level.get("min", 0) != 0:
            errors.append(f"{where}: integration.level must range 0..max with max in 1..65535")
        if check_commands:
            if light["level_command"] not in command_ids:
                errors.append(f"{where}: integration.level_command '{light['level_command']}' is not a command")
            else:
                level_command = next(c for c in commands if c["id"] == light["level_command"])
                if "brightness" not in [p["id"] for p in level_command.get("params", [])]:
                    errors.append(
                        f"{where}: integration.level_command '{light['level_command']}' must take a "
                        "'brightness' parameter (the adapter sends {\"brightness\": N})"
                    )
    return errors


def _unique_ids(ids: Sequence[str], where: Path | str, what: str) -> list[str]:
    errors = []
    seen: set[str] = set()
    for identifier in ids:
        if identifier in seen:
            errors.append(f"{where}: duplicate {what} identifier '{identifier}'")
        seen.add(identifier)
    return errors


def _field_errors(
    raw: Mapping[str, Any], where: str, allow_required: bool, *, stored: bool = False
) -> list[str]:
    """Check one value field; ``stored`` marks a state field or a parameter."""

    errors: list[str] = []
    values = list(raw.get("values", []))
    if len(set(values)) != len(values):
        errors.append(f"{where}: duplicate enum value in 'values'")
    if raw.get("required") is not None and not allow_required:
        errors.append(f"{where}: 'required' is only meaningful on command parameters")
    if "min" in raw and "max" in raw and raw["min"] > raw["max"]:
        errors.append(f"{where}: 'min' ({raw['min']}) is greater than 'max' ({raw['max']})")
    field = _build_field(raw)
    errors.extend(_default_errors(field, where))
    if (
        stored
        and field.type == "string"
        and field.max_length is None
        and isinstance(field.default, str)
        and len(field.default.encode("utf-8")) > STRING_DEFAULT_MAX_LENGTH
    ):
        errors.append(
            f"{where}: default {field.default!r} is longer than "
            f"{STRING_DEFAULT_MAX_LENGTH} bytes; set max_length"
        )
    errors.extend(_range_errors(field, where))
    return errors


def _range_errors(field: ValueField, where: str) -> list[str]:
    """Check that the default and the limits fit the generated C type."""

    limits = [("min", field.minimum), ("max", field.maximum)]
    if field.type == "float":
        # A default is reported by _default_errors().
        return [
            f"{where}: {key} {value!r} is not a finite number"
            for key, value in limits
            if value is not None and not _is_finite_float(value)
        ]
    if field.type not in INTEGER_RANGES:
        return []

    # A default of the wrong Python type is reported by _default_errors().
    if type(field.default) is int:
        limits.append(("default", field.default))

    low, high = INTEGER_RANGES[field.type]
    errors: list[str] = []
    for key, value in limits:
        if value is None:
            continue
        if isinstance(value, float) and not value.is_integer():
            errors.append(f"{where}: {key} {value!r} is not an integer")
        elif not low <= value <= high:
            errors.append(
                f"{where}: {key} {value!r} is outside the {field.type} range {low}..{high}"
            )
    return errors


def value_errors(field: ValueField, value: Any, where: str) -> list[str]:
    """Check a value given to ``field`` from outside its declaration.

    The value has the declared type, lies in ``min``/``max`` or in the enum
    values and fits the generated C type.
    """

    errors = _typed_value_errors(field, value, where, "value")
    if errors:
        return errors
    if field.type in INTEGER_RANGES:
        low, high = INTEGER_RANGES[field.type]
        if not low <= value <= high:
            errors.append(
                f"{where}: value {value!r} is outside the {field.type} range {low}..{high}"
            )
    return errors


def _is_finite_float(value: float | int) -> bool:
    """Whether ``value`` is a finite C ``float``; false for NaN and infinity."""

    return -FLOAT_MAX <= value <= FLOAT_MAX


def _default_errors(field: ValueField, where: str) -> list[str]:
    if not field.has_default:
        return []
    return _typed_value_errors(field, field.default, where, "default")


def _typed_value_errors(
    field: ValueField, value: Any, where: str, label: str
) -> list[str]:
    errors: list[str] = []
    if field.type == "bool":
        if not isinstance(value, bool):
            errors.append(f"{where}: {label} {value!r} is not a bool")
    elif field.type == "uint":
        if isinstance(value, bool) or not isinstance(value, int) or value < 0:
            errors.append(f"{where}: {label} {value!r} is not an unsigned integer")
    elif field.type == "int":
        if isinstance(value, bool) or not isinstance(value, int):
            errors.append(f"{where}: {label} {value!r} is not an integer")
    elif field.type == "float":
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            errors.append(f"{where}: {label} {value!r} is not a number")
        elif not _is_finite_float(value):
            errors.append(f"{where}: {label} {value!r} is not a finite number")
    elif field.type == "string":
        if not isinstance(value, str):
            errors.append(f"{where}: {label} {value!r} is not a string")
        elif field.max_length is not None and len(value.encode("utf-8")) > field.max_length:
            errors.append(
                f"{where}: {label} {value!r} is longer than max_length {field.max_length}"
            )
    elif field.type == "enum":
        if not isinstance(value, str) or value not in field.values:
            errors.append(
                f"{where}: {label} {value!r} is not one of {list(field.values)}"
            )

    if isinstance(value, (int, float)) and not isinstance(value, bool):
        if field.minimum is not None and value < field.minimum:
            errors.append(f"{where}: {label} {value!r} is below min {field.minimum!r}")
        if field.maximum is not None and value > field.maximum:
            errors.append(f"{where}: {label} {value!r} is above max {field.maximum!r}")
    return errors


# --------------------------------------------------------------------------
# Model construction (only called on a validated document)
# --------------------------------------------------------------------------


def _build_field(raw: Mapping[str, Any]) -> ValueField:
    return ValueField(
        id=raw["id"],
        type=raw["type"],
        description=raw.get("description", ""),
        unit=raw.get("unit", ""),
        values=tuple(raw.get("values", ())),
        default=raw.get("default"),
        has_default="default" in raw,
        minimum=raw.get("min"),
        maximum=raw.get("max"),
        required=bool(raw.get("required", False)),
        max_length=raw.get("max_length"),
    )


def _build_light(raw: Mapping[str, Any] | None) -> LightMapping | None:
    if raw is None:
        return None
    return LightMapping(
        power=raw["power"],
        power_command=raw["power_command"],
        level=raw.get("level", ""),
        level_command=raw.get("level_command", ""),
    )


def _build_canopen(
    raw: Mapping[str, Any] | None,
) -> CanopenConfig | None:
    if raw is None:
        return None
    return CanopenConfig(
        vendor_id=raw.get("vendor_id", 0),
        product_code=raw.get("product_code"),
        extra_tpdo_cob_ids=tuple(raw.get("extra_tpdo_cob_ids", ())),
        tpdo_event_timer_ms=int(
            raw.get("tpdo_event_timer_ms", DEFAULT_TPDO_EVENT_TIMER_MS)
        ),
    )


def configure_command() -> Command:
    """Device-level command every device has: write one configuration value."""

    return Command(
        id=CONFIGURE_COMMAND_ID,
        description="Write one configuration parameter of an entity or of the device.",
        params=(
            ValueField(id="entity", type="string"),
            ValueField(id="id", type="string", required=True),
            ValueField(id="value", type="string", required=True),
        ),
    )


def game_command() -> Command:
    """Device-level command every device has: set whether the game is active."""

    return Command(
        id=GAME_COMMAND_ID,
        description="Set whether the game is active.",
        params=(ValueField(id="active", type="bool", required=True),),
    )


def reset_command() -> Command:
    """Device-level command every device has: clear the fail-safe state."""

    return Command(id=RESET_COMMAND_ID, description="Clear the fail-safe state.")


def implicit_commands() -> tuple[Command, ...]:
    """The device-level commands of every device, in generated order."""

    return (configure_command(), game_command(), reset_command())


def contract_rev(
    device: DeviceContract,
    device_document: Mapping[str, Any],
    entity_type_documents: Mapping[str, Mapping[str, Any]],
) -> str:
    """Revision of one device contract: 8 hex digits of the contract SHA-256.

    The hash covers the effective contract: the device document and every entity
    type document it references, the model built from them (with the implicit
    device commands), the format version and the defaults that reach the wire.
    It is serialized as canonical JSON (keys sorted, no whitespace), so a change
    of key order does not change the revision.
    """

    model = asdict(replace(device, contract_rev="", source=None))
    del model["source"]
    canonical = json.dumps(
        {
            "format": CONTRACT_FORMAT_VERSION,
            "defaults": {
                "string_max_length": STRING_DEFAULT_MAX_LENGTH,
                "tpdo_event_timer_ms": DEFAULT_TPDO_EVENT_TIMER_MS,
                "tpdo_cob_ids": DEFAULT_TPDO_COB_IDS,
                "output_driving_commands": OUTPUT_DRIVING_COMMANDS,
            },
            "device": device_document,
            "entities": dict(entity_type_documents),
            "model": model,
        },
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=False,
    )
    digest = hashlib.sha256(canonical.encode("utf-8")).hexdigest()
    return digest[:8]


def _build_device(
    document: Mapping[str, Any],
    source: Path,
    entity_types: Mapping[str, Any] | None = None,
) -> DeviceContract:
    device = document["device"]
    entity_types = entity_types or {}
    entities: list[Entity] = []
    for entity in document["entities"]:
        declared = entity_types[entity["type"]]
        entities.append(
            Entity(
                id=entity["id"],
                name=entity["name"],
                kind=declared.kind,
                description=declared.description,
                state=declared.state,
                events=tuple(event.id for event in declared.events),
                event_definitions=declared.events,
                commands=tuple(
                    Command(
                        id=command.id,
                        description=command.description,
                        params=command.params,
                        entity=entity["id"],
                    )
                    for command in declared.commands
                ),
                parameters=declared.parameters,
                light=declared.light,
                type=entity["type"],
            )
        )
    referenced_documents: dict[str, Mapping[str, Any]] = {}
    for entity in document["entities"]:
        type_name = entity["type"]
        if type_name in referenced_documents:
            continue
        declared = entity_types.get(type_name)
        referenced_documents[type_name] = (
            declared.document if declared is not None and declared.document is not None else {}
        )

    model = DeviceContract(
        schema_version=document["schema_version"],
        id=device["id"],
        name=device["name"],
        description=device.get("description", ""),
        profile=device.get("profile", ""),
        entities=tuple(entities),
        commands=tuple(
            Command(
                id=command["id"],
                description=command["description"],
                params=tuple(_build_field(item) for item in command.get("params", [])),
            )
            for command in document["commands"]
        )
        + implicit_commands(),
        parameters=tuple(_build_field(item) for item in document["parameters"]),
        source=source,
        canopen=_build_canopen(document.get("canopen")),
    )
    return replace(
        model, contract_rev=contract_rev(model, document, referenced_documents)
    )
