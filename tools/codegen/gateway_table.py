"""Render the gateway's compiled-in CANopen decode tables.

The wire layout comes from :mod:`canopen_map`, the same mapping used to generate
node object dictionaries. The output is one self-contained C99 header with
static const tables, so a gateway can include exactly the device contracts it
supports without generating a separate source file for each one.
"""

from __future__ import annotations

from pathlib import Path
from typing import Sequence

import canopen_map
import cheader
import contract


DEFAULT_SDO_STRING_SIZE = 256


def _c_string(text: str) -> str:
    escaped = (
        text.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )
    return f'"{escaped}"'


def _source(device: contract.DeviceContract) -> str:
    if device.source is None:
        return device.id
    path = Path(device.source)
    try:
        return str(path.resolve().relative_to(contract.REPO_ROOT))
    except ValueError:
        return str(path)


def _state_fields(
    device: contract.DeviceContract,
) -> dict[tuple[str, str], contract.ValueField]:
    return {
        (entity.id, field.id): field
        for entity in device.entities
        for field in entity.state
    }


def _parameter_fields(
    device: contract.DeviceContract,
) -> dict[str, contract.ValueField]:
    fields = {field.id: field for field in device.parameters}
    for entity in device.entities:
        for field in entity.parameters:
            fields[f"{entity.id}.{field.id}"] = field
    return fields


def _command_fields(
    device: contract.DeviceContract,
) -> dict[str, contract.Command]:
    commands = {command.wire_name: command for command in device.commands}
    for entity in device.entities:
        for command in entity.commands:
            commands[command.wire_name] = command
    return commands


def _sdo_size(obj: canopen_map.ObjectEntry) -> int:
    if obj.size is not None:
        return obj.size
    return DEFAULT_SDO_STRING_SIZE if obj.data_type == "visible_string" else 0


def _event_fields(
    device: contract.DeviceContract,
) -> dict[tuple[str, str, str], contract.ValueField]:
    return {
        (entity.id, event.id, field.id): field
        for entity in device.entities
        for event in entity.event_definitions
        for field in event.data
    }


def _type_name(field: contract.ValueField) -> str:
    return f"HQ_CAN_GATEWAY_VALUE_{field.type.upper()}"


def _wire_type_name(data_type: str, field: contract.ValueField) -> str:
    """Gateway type of a state or event field; the uid is length and raw bytes."""

    if data_type == "octet_string":
        return "HQ_CAN_GATEWAY_VALUE_HEX"
    return _type_name(field)


def _render_device(
    device: contract.DeviceContract,
    mapping: canopen_map.CanopenMapping,
    device_index: int,
) -> tuple[list[str], list[str]]:
    definitions: list[str] = []
    state_fields = _state_fields(device)
    event_fields = _event_fields(device)
    parameter_fields = _parameter_fields(device)
    command_fields = _command_fields(device)
    tpdo_names: list[str] = []

    entity_tpdos = [tpdo for tpdo in mapping.tpdos if not tpdo.event_fifo]
    fifo_cob_id = next(
        (tpdo.cob_id for tpdo in mapping.tpdos if tpdo.event_fifo), 0
    )

    for tpdo_index, tpdo in enumerate(entity_tpdos):
        prefix = f"hq_can_gateway_d{device_index}_t{tpdo_index}"
        field_name = f"{prefix}_fields"
        rows: list[str] = []
        for field_index, entry in enumerate(tpdo.entries):
            obj = entry.object
            contract_field: contract.ValueField | None = None
            if obj.kind == "state":
                key = (obj.entity, obj.member)
                try:
                    contract_field = state_fields[key]
                except KeyError as exc:
                    raise contract.ContractError(
                        f"{_source(device)}: no contract field for TPDO object "
                        f"'{obj.name}'"
                    ) from exc
                type_name = _wire_type_name(obj.data_type, contract_field)
            elif obj.kind == "event":
                type_name = (
                    "HQ_CAN_GATEWAY_VALUE_BYTES"
                    if obj.member == "data"
                    else "HQ_CAN_GATEWAY_VALUE_UINT"
                )
            else:
                raise contract.ContractError(
                    f"{_source(device)}: unsupported TPDO object kind '{obj.kind}'"
                )

            enum_name = "NULL"
            enum_count = "0u"
            if contract_field is not None and contract_field.type == "enum":
                enum_name = f"{prefix}_f{field_index}_enum_values"
                enum_count = f"{len(contract_field.values)}u"
                definitions.append(
                    f"static const char *const {enum_name}[] = {{"
                )
                definitions.extend(
                    f"\t{_c_string(value)}," for value in contract_field.values
                )
                definitions.extend(["};", ""])
            rows.extend(
                [
                    "\t{",
                    f"\t\t.entity = {_c_string(obj.entity or tpdo.entity)},",
                    f"\t\t.field = {_c_string(obj.member or obj.name)},",
                    f"\t\t.type = {type_name},",
                    f"\t\t.offset = {entry.offset}u,",
                    f"\t\t.size = {obj.size or 0}u,",
                    f"\t\t.sdo_index = 0x{obj.index:X}u,",
                    f"\t\t.sdo_subindex = {obj.subindex}u,",
                    f"\t\t.enum_values = {enum_name},",
                    f"\t\t.enum_value_count = {enum_count},",
                    "\t},",
                ]
            )
        definitions.append(
            f"static const hq_can_gateway_tpdo_field_t {field_name}[] = {{"
        )
        definitions.extend(rows)
        definitions.extend(["};", ""])

        tpdo_name = f"{prefix}_tpdo"
        tpdo_names.append(tpdo_name)
        is_event = all(entry.object.kind == "event" for entry in tpdo.entries)
        definitions.extend(
            [
                f"static const hq_can_gateway_tpdo_t {tpdo_name} = {{",
                f"\t.number = {tpdo.number}u,",
                f"\t.cob_id_base = 0x{tpdo.cob_id:X}u,",
                f"\t.size = {tpdo.size}u,",
                f"\t.event = {'true' if is_event else 'false'},",
                f"\t.fields = {field_name},",
                f"\t.field_count = {len(tpdo.entries)}u,",
                "};",
                "",
            ]
        )

    tpdo_array = f"hq_can_gateway_d{device_index}_tpdos"
    if tpdo_names:
        definitions.append(
            f"static const hq_can_gateway_tpdo_t *const {tpdo_array}[] = {{"
        )
        definitions.extend(f"\t&{name}," for name in tpdo_names)
        definitions.extend(["};", ""])
        tpdo_pointer = tpdo_array
    else:
        tpdo_pointer = "NULL"

    event_names: list[str] = []
    for event_index, event in enumerate(mapping.events):
        prefix = f"hq_can_gateway_d{device_index}_e{event_index}"
        field_name = f"{prefix}_fields"
        rows: list[str] = []
        for field_index, field in enumerate(event.data):
            contract_field = event_fields[(event.entity, event.id, field.id)]
            enum_name = "NULL"
            enum_count = "0u"
            if contract_field.type == "enum":
                enum_name = f"{prefix}_f{field_index}_enum_values"
                enum_count = f"{len(contract_field.values)}u"
                definitions.append(
                    f"static const char *const {enum_name}[] = {{"
                )
                definitions.extend(
                    f"\t{_c_string(value)}," for value in contract_field.values
                )
                definitions.extend(["};", ""])
            rows.extend(
                [
                    "\t{",
                    f"\t\t.entity = {_c_string(event.entity)},",
                    f"\t\t.field = {_c_string(field.id)},",
                    f"\t\t.type = {_wire_type_name(field.data_type, contract_field)},",
                    f"\t\t.offset = {field.offset}u,",
                    f"\t\t.size = {field.size}u,",
                    f"\t\t.enum_values = {enum_name},",
                    f"\t\t.enum_value_count = {enum_count},",
                    "\t},",
                ]
            )
        field_pointer = "NULL"
        if rows:
            definitions.append(
                f"static const hq_can_gateway_tpdo_field_t {field_name}[] = {{"
            )
            definitions.extend(rows)
            definitions.extend(["};", ""])
            field_pointer = field_name
        event_name = f"{prefix}_event"
        event_names.append(event_name)
        definitions.extend(
            [
                f"static const hq_can_gateway_event_t {event_name} = {{",
                f"\t.index = 0x{event.index:X}u,",
                f"\t.entity = {_c_string(event.entity)},",
                f"\t.name = {_c_string(event.id)},",
                f"\t.code = {event.code}u,",
                f"\t.fields = {field_pointer},",
                f"\t.field_count = {len(event.data)}u,",
                "};",
                "",
            ]
        )

    event_array = f"hq_can_gateway_d{device_index}_events"
    if event_names:
        definitions.append(
            f"static const hq_can_gateway_event_t *const {event_array}[] = {{"
        )
        definitions.extend(f"\t&{name}," for name in event_names)
        definitions.extend(["};", ""])
        event_pointer = event_array
    else:
        event_pointer = "NULL"

    commands = [
        obj
        for obj in mapping.objects
        if obj.kind == "command" and obj.member == "trigger"
    ]
    # The implicit commands with a device object come after the command
    # records; their parameter, if any, is the object itself.
    implicit: list[tuple[contract.Command, canopen_map.ObjectEntry]] = []
    for command in device.commands:
        index = canopen_map.IMPLICIT_COMMAND_INDICES.get(command.id)
        if command.entity or index is None:
            continue
        implicit.extend(
            (command, obj)
            for obj in mapping.objects
            if obj.kind == "device" and obj.index == index
        )
    command_count = len(commands) + len(implicit)
    command_array = f"hq_can_gateway_d{device_index}_commands"
    if command_count:
        command_rows: list[str] = []
        for command_index, obj in enumerate(commands):
            prefix = f"hq_can_gateway_d{device_index}_c{command_index}"
            try:
                command = command_fields[obj.wire_name]
            except KeyError as exc:
                raise contract.ContractError(
                    f"{_source(device)}: no contract command for '{obj.wire_name}'"
                ) from exc
            objects = sorted(
                (
                    item
                    for item in mapping.objects
                    if item.kind == "command"
                    and item.index == obj.index
                    and item.member != "trigger"
                ),
                key=lambda item: item.subindex,
            )
            if len(objects) != len(command.params):
                raise contract.ContractError(
                    f"{_source(device)}: command '{obj.wire_name}' has inconsistent "
                    "CANopen parameters"
                )
            field_name = f"{prefix}_params"
            rows: list[str] = []
            for field_index, (param_obj, field) in enumerate(
                zip(objects, command.params)
            ):
                enum_name = "NULL"
                enum_count = "0u"
                if field.type == "enum":
                    enum_name = f"{prefix}_f{field_index}_enum_values"
                    enum_count = f"{len(field.values)}u"
                    definitions.append(
                        f"static const char *const {enum_name}[] = {{"
                    )
                    definitions.extend(
                        f"\t{_c_string(value)}," for value in field.values
                    )
                    definitions.extend(["};", ""])
                rows.extend(
                    [
                        "\t{",
                        f"\t\t.name = {_c_string(field.id)},",
                        f"\t\t.type = {_type_name(field)},",
                        f"\t\t.size = {_sdo_size(param_obj)}u,",
                        f"\t\t.subindex = {param_obj.subindex}u,",
                        f"\t\t.required = {'true' if field.required else 'false'},",
                        f"\t\t.enum_values = {enum_name},",
                        f"\t\t.enum_value_count = {enum_count},",
                        "\t},",
                    ]
                )
            param_pointer = "NULL"
            if rows:
                definitions.append(
                    f"static const hq_can_gateway_field_t {field_name}[] = {{"
                )
                definitions.extend(rows)
                definitions.extend(["};", ""])
                param_pointer = field_name
            command_rows.extend(
                [
                    "\t{",
                    f"\t\t.wire_name = {_c_string(obj.wire_name)},",
                    f"\t\t.index = 0x{obj.index:X}u,",
                    f"\t\t.params = {param_pointer},",
                    f"\t\t.param_count = {len(objects)}u,",
                    "\t},",
                ]
            )
        for position, (command, obj) in enumerate(implicit, start=len(commands)):
            field_name = f"hq_can_gateway_d{device_index}_c{position}_params"
            param_pointer = "NULL"
            if command.params:
                definitions.append(
                    f"static const hq_can_gateway_field_t {field_name}[] = {{"
                )
                for field in command.params:
                    definitions.extend(
                        [
                            "\t{",
                            f"\t\t.name = {_c_string(field.id)},",
                            f"\t\t.type = {_type_name(field)},",
                            f"\t\t.size = {_sdo_size(obj)}u,",
                            f"\t\t.subindex = {obj.subindex}u,",
                            f"\t\t.required = {'true' if field.required else 'false'},",
                            "\t\t.enum_values = NULL,",
                            "\t\t.enum_value_count = 0u,",
                            "\t},",
                        ]
                    )
                definitions.extend(["};", ""])
                param_pointer = field_name
            command_rows.extend(
                [
                    "\t{",
                    f"\t\t.wire_name = {_c_string(command.wire_name)},",
                    f"\t\t.index = 0x{obj.index:X}u,",
                    f"\t\t.params = {param_pointer},",
                    f"\t\t.param_count = {len(command.params)}u,",
                    "\t},",
                ]
            )
        definitions.append(
            f"static const hq_can_gateway_command_t {command_array}[] = {{"
        )
        definitions.extend(command_rows)
        definitions.extend(["};", ""])
        command_pointer = command_array
    else:
        command_pointer = "NULL"

    parameters = [obj for obj in mapping.objects if obj.kind == "parameter"]
    parameter_array = f"hq_can_gateway_d{device_index}_parameters"
    if parameters:
        rows: list[str] = []
        for parameter_index, obj in enumerate(parameters):
            try:
                field = parameter_fields[obj.wire_name]
            except KeyError as exc:
                raise contract.ContractError(
                    f"{_source(device)}: no contract field for parameter "
                    f"'{obj.wire_name}'"
                ) from exc
            enum_name = "NULL"
            enum_count = "0u"
            if field.type == "enum":
                enum_name = (
                    f"hq_can_gateway_d{device_index}_p{parameter_index}_enum_values"
                )
                enum_count = f"{len(field.values)}u"
                definitions.append(f"static const char *const {enum_name}[] = {{")
                definitions.extend(f"\t{_c_string(value)}," for value in field.values)
                definitions.extend(["};", ""])
            rows.extend(
                [
                    "\t{",
                    f"\t\t.wire_name = {_c_string(obj.wire_name)},",
                    f"\t\t.index = 0x{obj.index:X}u,",
                    "\t\t.field = {",
                    f"\t\t\t.name = {_c_string(field.id)},",
                    f"\t\t\t.type = {_type_name(field)},",
                    f"\t\t\t.size = {_sdo_size(obj)}u,",
                    f"\t\t\t.subindex = {obj.subindex}u,",
                    "\t\t\t.required = false,",
                    f"\t\t\t.enum_values = {enum_name},",
                    f"\t\t\t.enum_value_count = {enum_count},",
                    "\t\t},",
                    "\t},",
                ]
            )
        definitions.append(
            f"static const hq_can_gateway_parameter_t {parameter_array}[] = {{"
        )
        definitions.extend(rows)
        definitions.extend(["};", ""])
        parameter_pointer = parameter_array
    else:
        parameter_pointer = "NULL"

    row = [
        "\t{",
        f"\t\t.product_code = 0x{mapping.product_code:08X}u,",
        f"\t\t.revision = 0x{mapping.revision_number:08X}u,",
        f"\t\t.device_type = {_c_string(device.id)},",
        f"\t\t.meta_entities_json = {_c_string(cheader.meta_entities_json(device))},",
        f"\t\t.tpdos = {tpdo_pointer},",
        f"\t\t.tpdo_count = {len(entity_tpdos)}u,",
        f"\t\t.event_fifo_cob_id_base = 0x{fifo_cob_id:X}u,",
        f"\t\t.commands = {command_pointer},",
        f"\t\t.command_count = {command_count}u,",
        f"\t\t.parameters = {parameter_pointer},",
        f"\t\t.parameter_count = {len(parameters)}u,",
        f"\t\t.events = {event_pointer},",
        f"\t\t.event_count = {len(mapping.events)}u,",
        "\t},",
    ]
    return definitions, row


def render_gateway_table(
    devices: Sequence[contract.DeviceContract],
) -> str:
    """Render a deterministic header for ``devices`` in the supplied order."""

    if not devices:
        raise contract.ContractError("gateway table requires at least one device")
    mappings = [canopen_map.map_device(device) for device in devices]
    seen: dict[int, contract.DeviceContract] = {}
    for device, mapping in zip(devices, mappings):
        previous = seen.get(mapping.product_code)
        if previous is not None:
            raise contract.ContractError(
                f"{_source(device)}: duplicate product code "
                f"0x{mapping.product_code:08X} (also used by {_source(previous)})"
            )
        seen[mapping.product_code] = device

    out = [
        "/*",
        " * hq_can_gateway_table.h - generated by tools/codegen/generate.py. DO NOT EDIT.",
        " *",
        " * Device contracts:",
        *(f" *   {_source(device)}" for device in devices),
        " */",
        "#ifndef HQ_CAN_GATEWAY_TABLE_H",
        "#define HQ_CAN_GATEWAY_TABLE_H",
        "",
        '#include "hq_can_gateway.h"',
        "",
    ]
    rows: list[str] = []
    for index, (device, mapping) in enumerate(zip(devices, mappings)):
        definitions, row = _render_device(device, mapping, index)
        out.extend(definitions)
        rows.extend(row)
    out.append("static const hq_can_gateway_device_t hq_can_gateway_table[] = {")
    out.extend(rows)
    out.extend(
        [
            "};",
            "",
            f"#define HQ_CAN_GATEWAY_TABLE_COUNT {len(devices)}u",
            "",
            "#endif /* HQ_CAN_GATEWAY_TABLE_H */",
            "",
        ]
    )
    return "\n".join(out)
