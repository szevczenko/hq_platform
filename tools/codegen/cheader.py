"""Rendering of the C headers generated from the contracts.

Two headers are produced:

``hq_mqtt_topics.h``
    The topic identifiers of ``contracts/mqtt.asyncapi.yaml``: one
    ``HQ_MQTT_TOPIC_<CHANNEL>`` macro per channel and a table with the address,
    the QoS and the retention of every topic.

``hq_contract_<id>.h``
    The identifiers of one device contract: the contract identity, the entity,
    state field, command and parameter identifiers, their default values and
    ranges, and a metadata skeleton (tables plus a ``static inline`` accessor)
    that a transport can turn into the ``meta`` payload. Opt-in integration and
    ``hq_entity`` descriptor tables are emitted as well.

The headers are self-contained C99 apart from the public descriptor header of
an opt-in integration or entity table. Every generated symbol carries the
contract identifier as a prefix, so two generated headers can be included by
the same translation unit.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Sequence

from asyncapi import TOPIC_PREFIX, MqttContract, Topic
from contract import (
    STRING_DEFAULT_MAX_LENGTH,
    Command,
    ContractError,
    DeviceContract,
    Event,
    ValueField,
)

TOPICS_HEADER_NAME = "hq_mqtt_topics.h"
TOPICS_HEADER_GUARD = "HQ_MQTT_TOPICS_H"

#: C type of every value type of the contract format.
_VALUE_TYPE_ENUM = ("BOOL", "UINT", "INT", "FLOAT", "STRING", "ENUM")
_KIND_ENUM = ("PUZZLE", "LOCK", "SENSOR", "ACTUATOR", "SCREEN", "CONTROLLER")


# --------------------------------------------------------------------------
# Public entry points
# --------------------------------------------------------------------------


def topics_header_name() -> str:
    """Name of the generated MQTT topic header."""

    return TOPICS_HEADER_NAME


def device_header_name(device: DeviceContract) -> str:
    """Name of the generated header of one device contract."""

    return f"hq_contract_{device.id}.h"


def render_topics_header(contract: MqttContract, source: Path | None = None) -> str:
    """Render ``hq_mqtt_topics.h`` from the MQTT contract."""

    origin = _display(source or contract.source)
    out: list[str] = []
    out.extend(
        _banner(
            TOPICS_HEADER_NAME,
            [
                f"MQTT contract: {origin} (AsyncAPI {contract.spec_version}, "
                f"contract version {contract.version})",
                f"Topic namespace: {_c_string(TOPIC_PREFIX)}",
            ],
        )
    )
    out.append(f"#ifndef {TOPICS_HEADER_GUARD}")
    out.append(f"#define {TOPICS_HEADER_GUARD}")
    out.append("")
    out.append("#include <stdbool.h>")
    out.append("#include <stddef.h>")
    out.append("")
    out.append("/* ---- contract identity ---- */")
    out.append(f"#define HQ_MQTT_TOPIC_VERSION {_c_string(contract.version)}")
    out.append(f"#define HQ_MQTT_TOPIC_PREFIX {_c_string(TOPIC_PREFIX)}")
    out.append(f"#define HQ_MQTT_TOPIC_COUNT {len(contract.topics)}u")
    out.append("")
    out.append("/* ---- topic identifiers ---- */")
    for topic in contract.topics:
        out.append(f"#define {_topic_macro(topic)} {_c_string(topic.address)}")
    out.append("")
    out.append("/* ---- metadata skeleton ---- */")
    out.append(_TOPIC_META_STRUCT)
    out.append("")
    out.extend(_render_topic_accessor(contract))
    out.append("")
    out.append(f"#endif /* {TOPICS_HEADER_GUARD} */")
    out.append("")
    return "\n".join(out)


def render_device_header(
    device: DeviceContract,
    mqtt: MqttContract,
    source: Path | None = None,
    mqtt_source: Path | None = None,
) -> str:
    """Render ``hq_contract_<id>.h`` for one device contract."""

    origin = _display(source or device.source)
    mqtt_origin = _display(mqtt_source or mqtt.source)
    prefix = _device_prefix(device)
    guard = f"{prefix}_H"
    out: list[str] = []
    out.extend(
        _banner(
            device_header_name(device),
            [
                f"Device contract: {origin}",
                f"MQTT contract:   {mqtt_origin}",
            ],
        )
    )
    out.append(f"#ifndef {guard}")
    out.append(f"#define {guard}")
    out.append("")
    out.append("#include <stdbool.h>")
    out.append("#include <stddef.h>")
    out.append("#include <stdint.h>")
    out.append("")
    out.append(f'#include "{TOPICS_HEADER_NAME}"')
    out.append("")

    out.append("/* ---- contract identity ---- */")
    out.append(f"#define {prefix}_SCHEMA_VERSION {device.schema_version}")
    out.append(f"#define {prefix}_ID {_c_string(device.id)}")
    out.append(f"#define {prefix}_NAME {_c_string(device.name)}")
    out.append(f"#define {prefix}_DESCRIPTION {_c_string(device.description)}")
    out.append(f"#define {prefix}_PROFILE {_c_string(device.profile)}")
    out.append(f"#define {prefix}_REV {_c_string(device.contract_rev)}")
    out.append(f"#define {prefix}_REV_U32 0x{device.contract_rev}u")
    out.append("")

    out.extend(_render_value_type_enum(prefix))
    out.extend(_render_kind_enum(prefix))
    out.extend(_render_entities(device, prefix))
    out.extend(_render_state_fields(device, prefix))
    out.extend(_render_commands(device, prefix))
    out.extend(_render_parameters(device, prefix))
    out.extend(_render_metadata(device, prefix))
    out.extend(_render_integration_entities(device, prefix))
    out.extend(_render_entity_table(device, prefix))

    out.append(f"#endif /* {guard} */")
    out.append("")
    return "\n".join(out)


# --------------------------------------------------------------------------
# Sections
# --------------------------------------------------------------------------


def _render_value_type_enum(prefix: str) -> list[str]:
    out = ["/* ---- value types ---- */"]
    out.append(f"typedef enum {prefix.lower()}_value_type {{")
    for index, name in enumerate(_VALUE_TYPE_ENUM):
        out.append(f"\t{prefix}_VALUE_{name} = {index},")
    out.append(f"}} {prefix.lower()}_value_type_t;")
    out.append("")
    return out


def _render_kind_enum(prefix: str) -> list[str]:
    out = ["/* ---- entity kinds ---- */"]
    out.append(f"typedef enum {prefix.lower()}_entity_kind {{")
    for index, name in enumerate(_KIND_ENUM):
        out.append(f"\t{prefix}_KIND_{name} = {index},")
    out.append(f"}} {prefix.lower()}_entity_kind_t;")
    out.append("")
    return out


def _render_entities(device: DeviceContract, prefix: str) -> list[str]:
    out = ["/* ---- entities ---- */"]
    if device.entities:
        out.append(f"typedef enum {prefix.lower()}_entity {{")
        for index, entity in enumerate(device.entities):
            out.append(f"\t{prefix}_ENTITY_{_ident(entity.id)} = {index},")
        out.append(f"}} {prefix.lower()}_entity_t;")
    else:
        out.append("/* the contract declares no entity */")
    out.append("")
    out.append(f"#define {prefix}_ENTITY_COUNT {len(device.entities)}u")
    for entity in device.entities:
        entity_prefix = f"{prefix}_ENTITY_{_ident(entity.id)}"
        out.append(f"#define {entity_prefix}_ID {_c_string(entity.id)}")
        out.append(f"#define {entity_prefix}_NAME {_c_string(entity.name)}")
        out.append(f"#define {entity_prefix}_KIND {prefix}_KIND_{entity.kind.upper()}")
        out.append(f"#define {entity_prefix}_STATE_COUNT {len(entity.state)}u")
        out.append(f"#define {entity_prefix}_EVENT_COUNT {len(entity.events)}u")
    out.append("")
    return out


ENTITY_ID_MAX = 32  # HQ_INTEGRATION_ENTITY_ID_MAX_LEN
ENTITIES_MAX = 8  # HQ_INTEGRATION_ENTITIES_MAX
PATH_MAX = 48  # HQ_INTEGRATION_PATH_MAX_LEN
COMMAND_NAME_MAX_LEN = 48  # HQ_INTEGRATION_COMMAND_NAME_MAX_LEN
DICT_METHODS = frozenset(
    {"clear", "copy", "fromkeys", "get", "items", "keys", "pop", "popitem", "setdefault", "update", "values"}
)


def integration_entities(device: DeviceContract) -> list[dict[str, str]]:
    """Entity descriptors (hq_integration_entity_t members) of ``device``.

    An entity with an ``integration`` block becomes one dimmable light. Every
    other entity contributes one sensor per numeric, string or enum state field;
    bool state fields have no sensor form and are left out.
    """

    rows: list[dict[str, str]] = []
    for entity in device.entities:
        if entity.light is not None:
            light = entity.light
            level = next((f for f in entity.state if f.id == light.level), None)
            row = {
                "id": entity.id,
                "name": entity.name,
                "kind": "LIGHT",
                "state_path": f"{entity.id}.{light.power}",
                "command": light.power_command,
            }
            if level is not None:
                row["level_path"] = f"{entity.id}.{level.id}"
                row["level_command"] = light.level_command
                row["level_max"] = str(int(level.maximum))
            rows.append(row)
            continue
        for field in entity.state:
            if field.type == "bool":
                continue
            row = {
                "id": f"{entity.id}_{field.id}",
                "name": f"{entity.name} {field.id}",
                "kind": "SENSOR",
                "state_path": f"{entity.id}.{field.id}",
            }
            if field.unit:
                row["unit"] = field.unit
            rows.append(row)

    seen_ids: set[str] = set()
    seen_commands: set[str] = set()
    for row in rows:
        if len(row["id"]) > ENTITY_ID_MAX:
            raise ContractError(
                f"{device.id}: generated entity id '{row['id']}' is longer than {ENTITY_ID_MAX} characters"
            )
        if row["id"] in seen_ids:
            raise ContractError(f"{device.id}: generated entity id '{row['id']}' occurs twice")
        seen_ids.add(row["id"])
        for key in ("command", "level_command"):
            if key in row:
                if row[key] in seen_commands:
                    raise ContractError(
                        f"{device.id}: command '{row[key]}' is used by more than one integration role"
                    )
                seen_commands.add(row[key])
        for key in ("state_path", "level_path"):
            if key in row:
                if len(row[key]) > PATH_MAX:
                    raise ContractError(
                        f"{device.id}: state path '{row[key]}' is longer than {PATH_MAX} characters"
                    )
                if any(part in DICT_METHODS for part in row[key].split(".")):
                    raise ContractError(
                        f"{device.id}: state path '{row[key]}' has a segment Home Assistant "
                        f"reads as a dict method ({', '.join(sorted(DICT_METHODS))})"
                    )
    if len(rows) > ENTITIES_MAX:
        raise ContractError(
            f"{device.id}: {len(rows)} integration entities, the limit is {ENTITIES_MAX}"
        )
    return rows


def meta_entities(device: DeviceContract) -> list[dict[str, str]]:
    """Entity instances of the ``entities`` array of the ``meta`` payload."""

    return [
        {"id": entity.id, "type": entity.type, "name": entity.name}
        for entity in device.entities
    ]


def meta_entities_json(device: DeviceContract) -> str:
    """JSON array of the ``entities`` member of the ``meta`` payload."""

    return json.dumps(
        meta_entities(device), separators=(",", ":"), ensure_ascii=False
    )


def _render_integration_entities(device: DeviceContract, prefix: str) -> list[str]:
    # A contract the entity table cannot express must not break a build that
    # does not use the table: the problem surfaces as #error only when the
    # consumer opts in.
    try:
        rows = integration_entities(device)
        error = None
    except ContractError as exc:
        rows = []
        error = str(exc)
    out = [
        "/* ---- integration entity table ----",
        " * Opt in with `#define HQ_CONTRACT_INTEGRATION_ENTITIES` before including",
        " * this header. The table feeds hq_integration_config_t::entities. State",
        " * paths are <entity>.<state field> inside the state document the product",
        " * publishes. */",
        "#ifdef HQ_CONTRACT_INTEGRATION_ENTITIES",
        '#include "hq_integration.h"',
        "",
    ]
    if error is not None:
        out.append(f"#error {_c_string('integration entity table: ' + error)}")
        out.append("#endif /* HQ_CONTRACT_INTEGRATION_ENTITIES */")
        out.append("")
        return out
    out.append(f"#define {prefix}_INTEGRATION_ENTITY_COUNT {len(rows)}u")
    if not rows:
        out.append(f"#define {prefix.lower()}_integration_entities NULL")
    if rows:
        out.append(f"static const hq_integration_entity_t {prefix.lower()}_integration_entities[{len(rows)}] = {{")
        for row in rows:
            out.append("\t{")
            out.append(f"\t\t.id = {_c_string(row['id'])},")
            out.append(f"\t\t.name = {_c_string(row['name'])},")
            out.append(f"\t\t.kind = HQ_INTEGRATION_ENTITY_{row['kind']},")
            out.append(f"\t\t.state_path = {_c_string(row['state_path'])},")
            for key in ("unit", "command", "level_path", "level_command"):
                if key in row:
                    out.append(f"\t\t.{key} = {_c_string(row[key])},")
            if "level_max" in row:
                out.append(f"\t\t.level_max = {row['level_max']},")
            out.append("\t},")
        out.append("};")
    out.append("#endif /* HQ_CONTRACT_INTEGRATION_ENTITIES */")
    out.append("")
    return out


def _render_entity_table(device: DeviceContract, prefix: str) -> list[str]:
    lower = prefix.lower()
    out = [
        "/* ---- entity descriptor table ----",
        " * Opt in with `#define HQ_CONTRACT_ENTITY_TABLE` before including",
        " * this header. Entity-owned commands and parameters stay in their",
        " * instance; the device descriptor carries only device-level ones. */",
        "#ifdef HQ_CONTRACT_ENTITY_TABLE",
        '#include "hq_entity.h"',
        "",
    ]
    out.extend(_render_entity_storage(device, prefix))
    entities = []
    for index, entity in enumerate(device.entities):
        base = f"{lower}_entity_{index}_{_ident(entity.id).lower()}"
        names = {
            "state": f"{base}_state",
            "events": f"{base}_events",
            "event_descriptions": f"{base}_events_descriptions",
            "commands": f"{base}_commands",
            "parameters": f"{base}_parameters",
        }
        out.extend(_render_entity_fields(names["state"], entity.state, stored=True))
        event_definitions = entity.event_definitions
        if len(event_definitions) != len(entity.events):
            event_definitions = tuple(Event(id=event_id) for event_id in entity.events)
        out.extend(_render_entity_events(names["events"], event_definitions))
        out.extend(
            _render_entity_commands(names["commands"], entity.commands, entity.type)
        )
        out.extend(_render_entity_fields(names["parameters"], entity.parameters, stored=True))
        entities.append((entity, names))

    entities_name = f"{lower}_entities"
    count_members = {
        "state": "state_count",
        "events": "event_count",
        "commands": "command_count",
        "parameters": "parameter_count",
    }
    if entities:
        out.append(f"static const hq_entity_desc_t {entities_name}[] = {{")
        for entity, names in entities:
            out.append("\t{")
            out.append(f"\t\t.id = {_c_string(entity.id)},")
            out.append(f"\t\t.name = {_c_string(entity.name)},")
            out.append(f"\t\t.type = {_c_string(entity.type)},")
            for member, count in (
                ("state", len(entity.state)),
                ("events", len(entity.events)),
                ("commands", len(entity.commands)),
                ("parameters", len(entity.parameters)),
            ):
                name = names[member]
                out.append(f"\t\t.{member} = {_table_pointer(name, count)},")
                out.append(f"\t\t.{count_members[member]} = {count}u,")
            out.append(
                f"\t\t.event_descriptions = {_table_pointer(names['event_descriptions'], len(entity.events))},"
            )
            out.append(f"\t\t.event_description_count = {len(entity.events)}u,")
            out.append("\t},")
        out.append("};")
        out.append("")

    commands_name = f"{lower}_commands"
    parameters_name = f"{lower}_parameters"
    out.extend(_render_entity_commands(commands_name, device.commands))
    out.extend(_render_entity_fields(parameters_name, device.parameters, stored=True))
    out.append(f"static const hq_entity_device_desc_t {lower}_entity_table = {{")
    out.append(f"\t.id = {_c_string(device.id)},")
    out.append(f"\t.name = {_c_string(device.name)},")
    out.append(f"\t.entities = {_table_pointer(entities_name, len(entities))},")
    out.append(f"\t.entity_count = {len(entities)}u,")
    out.append(f"\t.commands = {_table_pointer(commands_name, len(device.commands))},")
    out.append(f"\t.command_count = {len(device.commands)}u,")
    out.append(
        f"\t.parameters = {_table_pointer(parameters_name, len(device.parameters))},"
    )
    out.append(f"\t.parameter_count = {len(device.parameters)}u,")
    out.append("};")
    out.append("#endif /* HQ_CONTRACT_ENTITY_TABLE */")
    out.append("")
    return out


def _string_max_length(field: ValueField) -> int:
    return field.max_length or STRING_DEFAULT_MAX_LENGTH


def _render_entity_storage(device: DeviceContract, prefix: str) -> list[str]:
    """Constants that size the storage array of hq_entity_init()."""

    fields = [field for entity in device.entities for field in entity.state]
    fields += device.parameters
    fields += [field for entity in device.entities for field in entity.parameters]
    string_bytes = sum(
        _string_max_length(field) + 1 for field in fields if field.type == "string"
    )
    return [
        f"#define {prefix}_STRING_BYTES {string_bytes}u",
        f"#define {prefix}_STORAGE_COUNT \\",
        f"\t({len(fields)}u + HQ_ENTITY_STRING_SLOTS({prefix}_STRING_BYTES))",
        "",
    ]


def _render_entity_fields(
    name: str, fields: Sequence[ValueField], *, stored: bool = False
) -> list[str]:
    out: list[str] = []
    for field in fields:
        if not field.values:
            continue
        values_name = _entity_enum_values_name(name, field)
        out.append(f"static const char *const {values_name}[] = {{")
        for value in field.values:
            out.append(f"\t{_c_string(value)},")
        out.append("};")
    if not fields:
        return out
    if out:
        out.append("")
    out.append(f"static const hq_entity_field_desc_t {name}[] = {{")
    for field in fields:
        out.append("\t{")
        out.append(f"\t\t.id = {_c_string(field.id)},")
        out.append(f"\t\t.type = HQ_ENTITY_VALUE_{field.type.upper()},")
        out.append(f"\t\t.unit = {_c_string(field.unit) if field.unit else 'NULL'},")
        out.append(f"\t\t.required = {_c_bool(field.required)},")
        out.append(
            f"\t\t.default_value = {_entity_value(field, field.default, field.has_default)},"
        )
        out.append(
            f"\t\t.min = {_entity_value(field, field.minimum, field.minimum is not None)},"
        )
        out.append(
            f"\t\t.max = {_entity_value(field, field.maximum, field.maximum is not None)},"
        )
        values_name = _entity_enum_values_name(name, field)
        out.append(f"\t\t.enum_values = {_table_pointer(values_name, len(field.values))},")
        out.append(f"\t\t.enum_value_count = {len(field.values)}u,")
        if field.type == "string" and (stored or field.max_length is not None):
            out.append(f"\t\t.max_length = {_string_max_length(field)}u,")
        out.append("\t},")
    out.append("};")
    out.append("")
    return out


def _render_entity_events(name: str, events: Sequence[Event]) -> list[str]:
    if not events:
        return []
    out = [f"static const char *const {name}[] = {{"]
    for event in events:
        out.append(f"\t{_c_string(event.id)},")
    out.extend(["};", ""])
    for event in events:
        out.extend(_render_entity_fields(f"{name}_{_ident(event.id)}_data", event.data))
    descriptions_name = f"{name}_descriptions"
    out.append(f"static const hq_entity_event_desc_t {descriptions_name}[] = {{")
    for event in events:
        data_name = f"{name}_{_ident(event.id)}_data"
        out.append("\t{")
        out.append(f"\t\t.id = {_c_string(event.id)},")
        out.append(f"\t\t.data = {_table_pointer(data_name, len(event.data))},")
        out.append(f"\t\t.data_count = {len(event.data)}u,")
        out.append("\t},")
    out.extend(["};", ""])
    return out


#: Commands, by entity type, that move an output.
_OUTPUT_DRIVING_COMMANDS = {"output": ("set", "pulse")}


def _render_entity_commands(
    name: str, commands: Sequence[Command], entity_type: str = ""
) -> list[str]:
    out: list[str] = []
    for command in commands:
        out.extend(_render_entity_fields(_entity_params_name(name, command), command.params))
    if not commands:
        return out
    out.append(f"static const hq_entity_command_desc_t {name}[] = {{")
    for command in commands:
        params_name = _entity_params_name(name, command)
        out.append("\t{")
        out.append(f"\t\t.id = {_c_string(command.id)},")
        out.append(f"\t\t.wire_name = {_c_string(command.wire_name)},")
        out.append(f"\t\t.description = {_c_string(command.description)},")
        out.append(f"\t\t.params = {_table_pointer(params_name, len(command.params))},")
        out.append(f"\t\t.param_count = {len(command.params)}u,")
        if command.id in _OUTPUT_DRIVING_COMMANDS.get(entity_type, ()):
            out.append("\t\t.drives_output = true,")
        out.append("\t},")
    out.append("};")
    out.append("")
    return out


def _entity_params_name(command_array: str, command: Command) -> str:
    return f"{command_array}_{_ident(command.id).lower()}_params"


def _entity_enum_values_name(field_array: str, field: ValueField) -> str:
    return f"{field_array}_{_ident(field.id).lower()}_enum_values"


def _entity_value(field: ValueField, value: Any, present: bool) -> str:
    if not present:
        return "{ .type = HQ_ENTITY_VALUE_NONE }"
    member = {
        "bool": "boolean",
        "uint": "uint_value",
        "int": "int_value",
        "float": "float_value",
        "string": "string",
        "enum": "string",
    }[field.type]
    if field.type == "bool":
        literal = _c_bool(bool(value))
    elif field.type in ("string", "enum"):
        literal = _c_string(str(value))
    else:
        literal = _c_number(value, field.type)
    return (
        f"{{ .type = HQ_ENTITY_VALUE_{field.type.upper()}, "
        f".as = {{ .{member} = {literal} }} }}"
    )


def _render_state_fields(device: DeviceContract, prefix: str) -> list[str]:
    fields = [(entity, field) for entity in device.entities for field in entity.state]
    out = ["/* ---- state fields ---- */"]
    if fields:
        out.append(f"typedef enum {prefix.lower()}_state {{")
        for index, (entity, field) in enumerate(fields):
            out.append(f"\t{prefix}_STATE_{_ident(entity.id)}_{_ident(field.id)} = {index},")
        out.append(f"}} {prefix.lower()}_state_t;")
    else:
        out.append("/* the contract declares no state field */")
    out.append("")
    out.append(f"#define {prefix}_STATE_COUNT {len(fields)}u")
    for entity, field in fields:
        field_prefix = f"{prefix}_STATE_{_ident(entity.id)}_{_ident(field.id)}"
        out.append(f"#define {field_prefix}_ID {_c_string(field.id)}")
        out.append(f"#define {field_prefix}_ENTITY {prefix}_ENTITY_{_ident(entity.id)}")
        out.append(f"#define {field_prefix}_TYPE {prefix}_VALUE_{field.type.upper()}")
        if field.unit:
            out.append(f"#define {field_prefix}_UNIT {_c_string(field.unit)}")
        if field.values:
            out.append(f"#define {field_prefix}_VALUES {_c_string('|'.join(field.values))}")
            out.append(f"#define {field_prefix}_VALUE_COUNT {len(field.values)}u")
    out.append("")
    return out


def _device_commands(device: DeviceContract) -> list:
    """Device-level commands (including the implicit ones) and entity commands."""

    commands = list(device.commands)
    for entity in device.entities:
        commands.extend(entity.commands)
    return commands


def _device_parameters(device: DeviceContract) -> list:
    """Device-level parameters and the parameters of every entity instance."""

    parameters = [(None, param) for param in device.parameters]
    for entity in device.entities:
        parameters.extend((entity, param) for param in entity.parameters)
    return parameters


def _command_symbol(prefix: str, command) -> str:
    if command.entity:
        return f"{prefix}_CMD_{_ident(command.entity)}_{_ident(command.id)}"
    return f"{prefix}_CMD_{_ident(command.id)}"


def _parameter_symbol(prefix: str, entity, param: ValueField) -> str:
    if entity is not None:
        return f"{prefix}_PARAM_{_ident(entity.id)}_{_ident(param.id)}"
    return f"{prefix}_PARAM_{_ident(param.id)}"


def _render_commands(device: DeviceContract, prefix: str) -> list[str]:
    commands = _device_commands(device)
    out = ["/* ---- commands ---- */"]
    if commands:
        out.append(f"typedef enum {prefix.lower()}_command {{")
        for index, command in enumerate(commands):
            out.append(f"\t{_command_symbol(prefix, command)} = {index},")
        out.append(f"}} {prefix.lower()}_command_t;")
    else:
        out.append("/* the contract declares no command */")
    out.append("")
    out.append(f"#define {prefix}_COMMAND_COUNT {len(commands)}u")
    for command in commands:
        command_prefix = _command_symbol(prefix, command)
        out.append(f"#define {command_prefix}_ID {_c_string(command.wire_name)}")
        out.append(f"#define {command_prefix}_PARAM_COUNT {len(command.params)}u")
        for param in command.params:
            param_prefix = f"{command_prefix}_PARAM_{_ident(param.id)}"
            out.append(f"#define {param_prefix}_ID {_c_string(param.id)}")
            out.append(f"#define {param_prefix}_TYPE {prefix}_VALUE_{param.type.upper()}")
            out.append(f"#define {param_prefix}_REQUIRED {_c_bool(param.required)}")
            out.extend(_value_macros(param, param_prefix, prefix))
    out.append("")
    return out


def _render_parameters(device: DeviceContract, prefix: str) -> list[str]:
    parameters = _device_parameters(device)
    out = ["/* ---- parameters ---- */"]
    if parameters:
        out.append(f"typedef enum {prefix.lower()}_parameter {{")
        for index, (entity, param) in enumerate(parameters):
            out.append(f"\t{_parameter_symbol(prefix, entity, param)} = {index},")
        out.append(f"}} {prefix.lower()}_parameter_t;")
    else:
        out.append("/* the contract declares no parameter */")
    out.append("")
    out.append(f"#define {prefix}_PARAMETER_COUNT {len(parameters)}u")
    for entity, param in parameters:
        param_prefix = _parameter_symbol(prefix, entity, param)
        out.append(f"#define {param_prefix}_ID {_c_string(param.id)}")
        if entity is not None:
            out.append(
                f"#define {param_prefix}_ENTITY "
                f"{prefix}_ENTITY_{_ident(entity.id)}"
            )
        out.append(f"#define {param_prefix}_TYPE {prefix}_VALUE_{param.type.upper()}")
        out.extend(_value_macros(param, param_prefix, prefix))
    out.append("")
    return out


def _value_macros(field: ValueField, field_prefix: str, prefix: str) -> list[str]:
    """Default value, range and enum domain of one value field."""

    out: list[str] = []
    if field.unit:
        out.append(f"#define {field_prefix}_UNIT {_c_string(field.unit)}")
    if field.values:
        out.append(f"#define {field_prefix}_VALUES {_c_string('|'.join(field.values))}")
        out.append(f"#define {field_prefix}_VALUE_COUNT {len(field.values)}u")
    if field.has_default:
        if field.type == "enum":
            out.append(f"#define {field_prefix}_DEFAULT_NAME {_c_string(str(field.default))}")
            out.append(
                f"#define {field_prefix}_DEFAULT_INDEX "
                f"{field.values.index(field.default)}u"
            )
        else:
            out.append(f"#define {field_prefix}_DEFAULT {_c_literal(field)}")
    if field.minimum is not None:
        out.append(f"#define {field_prefix}_MIN {_c_number(field.minimum, field.type)}")
    if field.maximum is not None:
        out.append(f"#define {field_prefix}_MAX {_c_number(field.maximum, field.type)}")
    return out


def _render_metadata(device: DeviceContract, prefix: str) -> list[str]:
    lower = prefix.lower()
    state_fields = [(entity, field) for entity in device.entities for field in entity.state]
    events = [(entity, name) for entity in device.entities for name in entity.events]

    out = ["/* ---- metadata skeleton ---- */"]
    out.append(
        f"#define {prefix}_META_ENTITIES_JSON "
        f"{_c_string(meta_entities_json(device))}"
    )
    out.append(f"typedef struct {lower}_entity_meta {{")
    out.append("\tconst char *id;")
    out.append("\tconst char *name;")
    out.append(f"\t{lower}_entity_kind_t kind;")
    out.append("\tsize_t state_offset;")
    out.append("\tsize_t state_count;")
    out.append("\tsize_t event_offset;")
    out.append("\tsize_t event_count;")
    out.append(f"}} {lower}_entity_meta_t;")
    out.append("")
    out.append(f"typedef struct {lower}_state_meta {{")
    out.append("\tconst char *entity;")
    out.append("\tconst char *id;")
    out.append(f"\t{lower}_value_type_t type;")
    out.append("\tconst char *unit;")
    out.append("\tconst char *values;")
    out.append(f"}} {lower}_state_meta_t;")
    out.append("")
    out.append(f"typedef struct {lower}_event_meta {{")
    out.append("\tconst char *entity;")
    out.append("\tconst char *name;")
    out.append(f"}} {lower}_event_meta_t;")
    out.append("")
    out.append(f"typedef struct {lower}_command_meta {{")
    out.append("\tconst char *id;")
    out.append("\tconst char *description;")
    out.append("\tsize_t param_count;")
    out.append(f"}} {lower}_command_meta_t;")
    out.append("")
    out.append(f"typedef struct {lower}_parameter_meta {{")
    out.append("\tconst char *id;")
    out.append(f"\t{lower}_value_type_t type;")
    out.append("\tconst char *unit;")
    out.append(f"}} {lower}_parameter_meta_t;")
    out.append("")
    out.append(f"typedef struct {lower}_meta {{")
    out.append("\tunsigned schema_version;")
    out.append("\tconst char *id;")
    out.append("\tconst char *name;")
    out.append("\tconst char *profile;")
    out.append("\tsize_t entity_count;")
    out.append(f"\tconst {lower}_entity_meta_t *entities;")
    out.append("\tsize_t state_count;")
    out.append(f"\tconst {lower}_state_meta_t *state;")
    out.append("\tsize_t event_count;")
    out.append(f"\tconst {lower}_event_meta_t *events;")
    out.append("\tsize_t command_count;")
    out.append(f"\tconst {lower}_command_meta_t *commands;")
    out.append("\tsize_t parameter_count;")
    out.append(f"\tconst {lower}_parameter_meta_t *parameters;")
    out.append(f"}} {lower}_meta_t;")
    out.append("")

    out.extend(
        [
            "static inline const char *",
            f"{lower}_value_type_name({lower}_value_type_t type)",
            "{",
            "\tswitch (type) {",
        ]
    )
    for name in _VALUE_TYPE_ENUM:
        out.append(f"\tcase {prefix}_VALUE_{name}:")
        out.append(f'\t\treturn "{name.lower()}";')
    out.append("\t}")
    out.append('\treturn "unknown";')
    out.append("}")
    out.append("")

    out.append(f"static inline const {lower}_meta_t *")
    out.append(f"{lower}_meta(void)")
    out.append("{")

    # Rows of every metadata table. A table that the contract leaves empty is
    # not emitted at all: an empty initializer list is not valid C99, and the
    # meta structure then carries a NULL pointer with a count of zero.
    entity_rows = []
    state_offset = 0
    event_offset = 0
    for entity in device.entities:
        entity_rows.append(
            "\t\t{"
            + ", ".join(
                [
                    _c_string(entity.id),
                    _c_string(entity.name),
                    f"{prefix}_KIND_{entity.kind.upper()}",
                    f"{state_offset}u",
                    f"{len(entity.state)}u",
                    f"{event_offset}u",
                    f"{len(entity.events)}u",
                ]
            )
            + "},"
        )
        state_offset += len(entity.state)
        event_offset += len(entity.events)

    state_rows = [
        "\t\t{"
        + ", ".join(
            [
                _c_string(entity.id),
                _c_string(field.id),
                f"{prefix}_VALUE_{field.type.upper()}",
                _c_string(field.unit) if field.unit else "NULL",
                _c_string("|".join(field.values)) if field.values else "NULL",
            ]
        )
        + "},"
        for entity, field in state_fields
    ]

    event_rows = [
        "\t\t{" + ", ".join([_c_string(entity.id), _c_string(name)]) + "},"
        for entity, name in events
    ]

    commands = _device_commands(device)
    parameters = _device_parameters(device)

    command_rows = [
        "\t\t{"
        + ", ".join(
            [_c_string(command.wire_name), _c_string(command.description), f"{len(command.params)}u"]
        )
        + "},"
        for command in commands
    ]

    parameter_rows = [
        "\t\t{"
        + ", ".join(
            [
                _c_string(f"{entity.id}.{param.id}" if entity is not None else param.id),
                f"{prefix}_VALUE_{param.type.upper()}",
                _c_string(param.unit) if param.unit else "NULL",
            ]
        )
        + "},"
        for entity, param in parameters
    ]

    for name, type_name, rows in (
        ("entities", f"{lower}_entity_meta_t", entity_rows),
        ("state", f"{lower}_state_meta_t", state_rows),
        ("events", f"{lower}_event_meta_t", event_rows),
        ("commands", f"{lower}_command_meta_t", command_rows),
        ("parameters", f"{lower}_parameter_meta_t", parameter_rows),
    ):
        if not rows:
            continue
        out.append(f"\tstatic const {type_name} {name}[] = {{")
        out.extend(rows)
        out.append("\t};")

    out.append(f"\tstatic const {lower}_meta_t meta = {{")
    out.append(f"\t\t{prefix}_SCHEMA_VERSION,")
    out.append(f"\t\t{prefix}_ID,")
    out.append(f"\t\t{prefix}_NAME,")
    out.append(f"\t\t{prefix}_PROFILE,")
    out.append(f"\t\t{_table_length('entities', len(device.entities))},")
    out.append(f"\t\t{_table_pointer('entities', len(device.entities))},")
    out.append(f"\t\t{_table_length('state', len(state_fields))},")
    out.append(f"\t\t{_table_pointer('state', len(state_fields))},")
    out.append(f"\t\t{_table_length('events', len(events))},")
    out.append(f"\t\t{_table_pointer('events', len(events))},")
    out.append(f"\t\t{_table_length('commands', len(commands))},")
    out.append(f"\t\t{_table_pointer('commands', len(commands))},")
    out.append(f"\t\t{_table_length('parameters', len(parameters))},")
    out.append(f"\t\t{_table_pointer('parameters', len(parameters))},")
    out.append("\t};")
    out.append("\treturn &meta;")
    out.append("}")
    out.append("")
    return out


def _render_topic_accessor(contract: MqttContract) -> list[str]:
    out = [
        "static inline const hq_mqtt_topic_meta_t *",
        "hq_mqtt_topic_table(size_t *count)",
        "{",
        "\tstatic const hq_mqtt_topic_meta_t topics[] = {",
    ]
    for topic in contract.topics:
        out.append(
            "\t\t{"
            + ", ".join(
                [
                    _c_string(topic.key),
                    _topic_macro(topic),
                    f"{topic.qos}u",
                    _c_bool(topic.retained),
                ]
            )
            + "},"
        )
    out.append("\t};")
    out.append("")
    out.append("\tif (count != NULL) {")
    out.append("\t\t*count = sizeof(topics) / sizeof(topics[0]);")
    out.append("\t}")
    out.append("\treturn topics;")
    out.append("}")
    return out


_TOPIC_META_STRUCT = """\
typedef struct hq_mqtt_topic_meta {
\tconst char *name;
\tconst char *topic;
\tunsigned qos;
\tbool retained;
} hq_mqtt_topic_meta_t;"""


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------


def _banner(name: str, details: Sequence[str]) -> list[str]:
    lines = [
        "/*",
        f" * {name} - generated by tools/codegen/generate.py. DO NOT EDIT.",
        " *",
    ]
    lines.extend(f" * {detail}" for detail in details)
    lines.extend(
        [
            " *",
            " * The file is written to the build directory on every build; change the",
            " * contract and regenerate instead of editing this file.",
            " */",
        ]
    )
    return lines


def _device_prefix(device: DeviceContract) -> str:
    return f"HQ_CONTRACT_{_ident(device.id)}"


def _topic_macro(topic: Topic) -> str:
    return f"HQ_MQTT_TOPIC_{_ident(topic.key)}"


def _ident(text: str) -> str:
    """Upper-case C identifier fragment of a contract identifier."""

    return "".join(char.upper() if char.isalnum() else "_" for char in text)


def _c_string(text: str) -> str:
    """C string literal of ``text``."""

    escaped = (
        text.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )
    return f'"{escaped}"'


def _c_bool(value: bool) -> str:
    return "true" if value else "false"


def _c_literal(field: ValueField) -> str:
    if field.type == "bool":
        return _c_bool(bool(field.default))
    if field.type == "string":
        return _c_string(str(field.default))
    return _c_number(field.default, field.type)


def _c_number(value: float | int, value_type: str) -> str:
    if value_type == "uint":
        return f"{int(value)}u"
    if value_type == "int":
        return f"{int(value)}"
    if value_type == "float":
        return f"{float(value)!r}f"
    return str(value)


def _table_length(name: str, count: int) -> str:
    return f"sizeof({name}) / sizeof({name}[0])" if count else "0u"


def _table_pointer(name: str, count: int) -> str:
    return name if count else "NULL"


def _display(path: Path | None) -> str:
    """Repository-relative path for the header banner."""

    if path is None:
        return "<unknown>"
    path = Path(path)
    try:
        return str(path.resolve().relative_to(_repo_root()))
    except ValueError:
        return str(path)


def _repo_root() -> Path:
    return Path(__file__).resolve().parents[2]
