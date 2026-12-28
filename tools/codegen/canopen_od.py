"""Generate a CANopenNode v4 object dictionary from a device contract.

The DS-301 communication objects match the escape-room reference dictionary.
Application records and TPDO mappings come from :mod:`canopen_map`; no product
specific indices are duplicated here.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Mapping, Sequence

import canopen_map
from contract import (
    ContractError,
    IMPLICIT_COMMAND_IDS,
    DeviceContract,
    ValueField,
)

#: Node ID used for the SDO client entry and as the documented default of a node.
#: The node ID of a running node is chosen at run time; TPDO COB-IDs in the
#: generated dictionary are bases to which the stack adds that node ID.
DEFAULT_NODE_ID = 1
DEFAULT_SDO_STRING_SIZE = 256
_RPDO_COUNT = 4
_MAX_PDO_MAPPED_OBJECTS = 8


@dataclass(frozen=True)
class _Field:
    name: str
    c_type: str
    size: int
    attribute: str
    subindex: int = 0
    initial: str | None = None
    array_size: int | None = None


@dataclass(frozen=True)
class _Object:
    index: int
    name: str
    storage: str
    kind: str
    fields: tuple[_Field, ...] = ()
    array_size: int = 0
    element_type: str = ""
    element_size: int = 0
    element_attribute: str = ""
    array_initial: tuple[str, ...] | None = None

    @property
    def member(self) -> str:
        return f"x{self.name}"

    @property
    def od_member(self) -> str:
        return f"o_{self.name}"

    @property
    def subentries(self) -> int:
        if self.kind == "ARR":
            return self.array_size + 1
        if self.kind == "REC":
            return len(self.fields)
        return 1


def canopen_header_name(device: DeviceContract) -> str:
    """Name of the generated contract-specific CANopen index header."""

    return f"hq_contract_{device.id}_canopen.h"


def _ident(text: str) -> str:
    result = "".join(character if character.isalnum() else "_" for character in text)
    return result.strip("_")


def _macro(text: str) -> str:
    return _ident(text).upper()


def _hex(value: int, digits: int = 8) -> str:
    return f"0x{value:0{digits}X}u"


def _c_string(text: str) -> str:
    escaped = (
        text.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )
    return f'"{escaped}"'


def _source(device: DeviceContract) -> str:
    return str(device.source) if device.source is not None else device.id


def _error(device: DeviceContract, message: str) -> ContractError:
    return ContractError(f"{_source(device)}: CANopen: {message}")


def _var(
    index: int,
    suffix: str,
    storage: str,
    c_type: str,
    size: int,
    attribute: str,
    initial: str | None = None,
) -> _Object:
    return _Object(
        index,
        f"{index:04X}_{suffix}",
        storage,
        "VAR",
        (_Field(suffix, c_type, size, attribute, initial=initial),),
    )


def _array(
    index: int,
    suffix: str,
    storage: str,
    count: int,
    element_type: str,
    element_size: int,
    element_attribute: str,
    sub0_attribute: str,
    sub0_initial: str | None,
    array_initial: tuple[str, ...] | None = None,
) -> _Object:
    return _Object(
        index=index,
        name=f"{index:04X}_{suffix}",
        storage=storage,
        kind="ARR",
        fields=(_Field("sub0", "uint8_t", 1, sub0_attribute, initial=sub0_initial),),
        array_size=count,
        element_type=element_type,
        element_size=element_size,
        element_attribute=element_attribute,
        array_initial=array_initial,
    )


def _record(index: int, suffix: str, storage: str, fields: Sequence[_Field]) -> _Object:
    return _Object(index, f"{index:04X}_{suffix}", storage, "REC", tuple(fields))


def _pdo_mapping_object(index: int, suffix: str, values: Sequence[int]) -> _Object:
    fields = [
        _Field(
            "numberOfMappedApplicationObjectsInPDO",
            "uint8_t",
            1,
            "ODA_SDO_RW",
            initial=str(len(values)),
        )
    ]
    for subindex in range(1, _MAX_PDO_MAPPED_OBJECTS + 1):
        value = values[subindex - 1] if subindex <= len(values) else 0
        fields.append(
            _Field(
                f"applicationObject{subindex}",
                "uint32_t",
                4,
                "ODA_SDO_RW | ODA_MB",
                subindex=subindex,
                initial=_hex(value),
            )
        )
    return _record(index, suffix, "OD_PERSIST_COMM", fields)


def _communication_objects(
    mapping: canopen_map.CanopenMapping,
) -> list[_Object]:
    persist = "OD_PERSIST_COMM"
    ram = "OD_RAM"
    objects = [
        _var(0x1000, "deviceType", persist, "uint32_t", 4, "ODA_SDO_R | ODA_MB", "0u"),
        _var(0x1001, "errorRegister", ram, "uint8_t", 1, "ODA_SDO_R | ODA_TPDO", "0u"),
        _array(
            0x1003,
            "pre_definedErrorField",
            "",
            16,
            "uint32_t",
            4,
            "ODA_SDO_R | ODA_MB",
            "ODA_SDO_RW",
            None,
        ),
        _var(0x1005, "COB_ID_SYNCMessage", persist, "uint32_t", 4, "ODA_SDO_RW | ODA_MB", _hex(0x80)),
        _var(0x1006, "communicationCyclePeriod", persist, "uint32_t", 4, "ODA_SDO_RW | ODA_MB", "0u"),
        _var(0x1007, "synchronousWindowLength", persist, "uint32_t", 4, "ODA_SDO_RW | ODA_MB", "0u"),
        _array(
            0x1010,
            "storeParameters",
            ram,
            4,
            "uint32_t",
            4,
            "ODA_SDO_RW | ODA_MB",
            "ODA_SDO_R",
            "4u",
            ("1u", "1u", "1u", "1u"),
        ),
        _array(
            0x1011,
            "restoreDefaultParameters",
            ram,
            4,
            "uint32_t",
            4,
            "ODA_SDO_RW | ODA_MB",
            "ODA_SDO_R",
            "4u",
            ("1u", "1u", "1u", "1u"),
        ),
        _var(0x1012, "COB_IDTimeStampObject", persist, "uint32_t", 4, "ODA_SDO_RW | ODA_MB", _hex(0x100)),
        _var(0x1014, "COB_ID_EMCY", persist, "uint32_t", 4, "ODA_SDO_RW | ODA_MB", _hex(0x80)),
        _var(0x1015, "inhibitTimeEMCY", persist, "uint16_t", 2, "ODA_SDO_RW | ODA_MB", "0u"),
        _array(
            0x1016,
            "consumerHeartbeatTime",
            persist,
            8,
            "uint32_t",
            4,
            "ODA_SDO_RW | ODA_MB",
            "ODA_SDO_R",
            "8u",
        ),
        _var(0x1017, "producerHeartbeatTime", persist, "uint16_t", 2, "ODA_SDO_RW | ODA_MB", _hex(0x1F4, 4)),
        _record(
            0x1018,
            "identity",
            persist,
            [
                _Field("highestSub_indexSupported", "uint8_t", 1, "ODA_SDO_R", initial="4u"),
                _Field("vendor_ID", "uint32_t", 4, "ODA_SDO_R | ODA_MB", 1, _hex(mapping.vendor_id)),
                _Field("productCode", "uint32_t", 4, "ODA_SDO_R | ODA_MB", 2, _hex(mapping.product_code)),
                _Field("revisionNumber", "uint32_t", 4, "ODA_SDO_R | ODA_MB", 3, _hex(mapping.revision_number)),
                _Field("serialNumber", "uint32_t", 4, "ODA_SDO_R | ODA_MB", 4, "0u"),
            ],
        ),
        _var(0x1019, "synchronousCounterOverflowValue", persist, "uint8_t", 1, "ODA_SDO_RW", "0u"),
        _record(
            0x1200,
            "SDOServerParameter",
            ram,
            [
                _Field("highestSub_indexSupported", "uint8_t", 1, "ODA_SDO_R", initial="2u"),
                _Field("COB_IDClientToServerRx", "uint32_t", 4, "ODA_SDO_R | ODA_TPDO | ODA_MB", 1, _hex(0x600)),
                _Field("COB_IDServerToClientTx", "uint32_t", 4, "ODA_SDO_R | ODA_TPDO | ODA_MB", 2, _hex(0x580)),
            ],
        ),
        _record(
            0x1280,
            "SDOClientParameter",
            persist,
            [
                _Field("highestSub_indexSupported", "uint8_t", 1, "ODA_SDO_R", initial="3u"),
                _Field("COB_IDClientToServerTx", "uint32_t", 4, "ODA_SDO_RW | ODA_TRPDO | ODA_MB", 1, _hex(0x80000000)),
                _Field("COB_IDServerToClientRx", "uint32_t", 4, "ODA_SDO_RW | ODA_TRPDO | ODA_MB", 2, _hex(0x80000000)),
                _Field("node_IDOfTheSDOServer", "uint8_t", 1, "ODA_SDO_RW", 3, f"{DEFAULT_NODE_ID}u"),
            ],
        ),
    ]

    for number in range(1, _RPDO_COUNT + 1):
        objects.append(
            _record(
                0x1400 + number - 1,
                "RPDOCommunicationParameter",
                persist,
                [
                    _Field("highestSub_indexSupported", "uint8_t", 1, "ODA_SDO_R", initial="5u"),
                    _Field(
                        "COB_IDUsedByRPDO",
                        "uint32_t",
                        4,
                        "ODA_SDO_RW | ODA_MB",
                        1,
                        _hex(0x80000000 | (0x200 + (number - 1) * 0x100)),
                    ),
                    _Field("transmissionType", "uint8_t", 1, "ODA_SDO_RW", 2, "0xFEu"),
                    _Field("eventTimer", "uint16_t", 2, "ODA_SDO_RW | ODA_MB", 5, "0u"),
                ],
            )
        )
        objects.append(_pdo_mapping_object(0x1600 + number - 1, "RPDOMappingParameter", ()))

    for tpdo in mapping.tpdos:
        objects.append(
            _record(
                tpdo.communication_index,
                "TPDOCommunicationParameter",
                persist,
                [
                    _Field("highestSub_indexSupported", "uint8_t", 1, "ODA_SDO_R", initial="6u"),
                    _Field(
                        "COB_IDUsedByTPDO",
                        "uint32_t",
                        4,
                        "ODA_SDO_RW | ODA_MB",
                        1,
                        _hex(tpdo.cob_id),
                    ),
                    _Field("transmissionType", "uint8_t", 1, "ODA_SDO_RW", 2, "0xFEu"),
                    _Field("inhibitTime", "uint16_t", 2, "ODA_SDO_RW | ODA_MB", 3, "0u"),
                    _Field(
                        "eventTimer",
                        "uint16_t",
                        2,
                        "ODA_SDO_RW | ODA_MB",
                        5,
                        f"{mapping.tpdo_event_timer_ms}u",
                    ),
                    _Field("SYNCStartValue", "uint8_t", 1, "ODA_SDO_RW", 6, "0u"),
                ],
            )
        )
        mapped = [
            (entry.object.index << 16)
            | (entry.object.subindex << 8)
            | ((entry.object.size or 0) * 8)
            for entry in tpdo.entries
        ]
        objects.append(_pdo_mapping_object(tpdo.mapping_index, "TPDOMappingParameter", mapped))

    return objects


def _contract_fields(device: DeviceContract) -> dict[tuple[str, str, str], ValueField]:
    fields: dict[tuple[str, str, str], ValueField] = {}
    for entity in device.entities:
        for field in entity.state:
            wire_name = f"{entity.id}.{field.id}"
            fields[("state", wire_name, field.id)] = field
        for parameter in entity.parameters:
            wire_name = f"{entity.id}.{parameter.id}"
            fields[("parameter", wire_name, parameter.id)] = parameter
    for parameter in device.parameters:
        fields[("parameter", parameter.id, parameter.id)] = parameter

    commands = [
        command
        for command in device.commands
        if command.entity or command.id not in IMPLICIT_COMMAND_IDS
    ] + [command for entity in device.entities for command in entity.commands]
    for command in commands:
        for parameter in command.params:
            fields[("command", command.wire_name, parameter.id)] = parameter
    return fields


def _default_literal(field: ValueField, size: int, device: DeviceContract) -> str | None:
    if not field.has_default:
        return None
    value = field.default
    if field.type == "bool":
        return "1u" if value else "0u"
    if field.type == "uint":
        return f"{int(value)}u"
    if field.type == "int":
        return str(int(value))
    if field.type == "float":
        return f"{float(value)!r}f"
    if field.type == "enum":
        return f"{field.values.index(value)}u"
    if field.type == "string":
        text = str(value)
        if len(text.encode("utf-8")) > size:
            raise _error(device, f"default string {text!r} exceeds its {size}-byte OD storage")
        return _c_string(text)
    raise _error(device, f"unsupported default value type {field.type!r}")


def _application_attribute(
    obj: canopen_map.ObjectEntry, mapped: bool
) -> str:
    access = {"ro": "ODA_SDO_R", "rw": "ODA_SDO_RW", "wo": "ODA_SDO_W"}[obj.access]
    attributes = [access]
    if mapped:
        attributes.append("ODA_TPDO")
    if obj.size is not None and obj.size > 1 and obj.data_type not in {
        "visible_string",
        "octet_string",
    }:
        attributes.append("ODA_MB")
    if obj.data_type == "visible_string":
        attributes.append("ODA_STR")
    return " | ".join(attributes)


def _application_field(
    device: DeviceContract,
    obj: canopen_map.ObjectEntry,
    mapped: bool,
    fields: Mapping[tuple[str, str, str], ValueField],
    sdo_string_size: int,
) -> _Field:
    size = obj.size
    if obj.data_type == "visible_string":
        size = size or sdo_string_size
        c_type = "char"
    elif obj.data_type == "octet_string":
        c_type = "uint8_t"
    else:
        c_type = {
            "boolean": "uint8_t",
            "uint8": "uint8_t",
            "uint16": "uint16_t",
            "uint32": "uint32_t",
            "int32": "int32_t",
            "float32": "float",
        }[obj.data_type]
    if size is None:
        raise _error(device, f"object '{obj.name}' has no storage size")

    name = obj.member or obj.name
    initial: str | None = None
    if obj.kind == "device" and obj.name == "liveness_timeout":
        initial = "60000u"
    else:
        field = fields.get((obj.kind, obj.wire_name, obj.member))
        # The uid is raw bytes with a length of zero until a tag is read.
        if field is not None and obj.data_type != "octet_string":
            initial = _default_literal(field, size, device)
    return _Field(
        _ident(name),
        c_type,
        size,
        _application_attribute(obj, mapped),
        subindex=obj.subindex,
        initial=initial,
        array_size=(
            size + 1
            if obj.data_type == "visible_string"
            else size if obj.data_type == "octet_string" else None
        ),
    )


def _application_suffix(objects: Sequence[canopen_map.ObjectEntry]) -> str:
    first = objects[0]
    if first.kind == "state":
        return f"{_ident(first.entity)}_state"
    if first.kind == "command":
        return f"{_ident(first.wire_name)}_command"
    if first.kind == "event":
        return f"{_ident(first.entity)}_event"
    if first.kind == "fifo":
        return "event_fifo"
    return _ident(first.name)


def _application_objects(
    device: DeviceContract,
    mapping: canopen_map.CanopenMapping,
    sdo_string_size: int,
) -> list[_Object]:
    mapped_objects = {
        (entry.object.index, entry.object.subindex)
        for tpdo in mapping.tpdos
        for entry in tpdo.entries
    }
    fields = _contract_fields(device)
    grouped: dict[int, list[canopen_map.ObjectEntry]] = {}
    for obj in mapping.objects:
        if obj.index != canopen_map.IDENTITY_INDEX:
            grouped.setdefault(obj.index, []).append(obj)

    objects: list[_Object] = []
    for index, entries in grouped.items():
        entries.sort(key=lambda item: item.subindex)
        record_fields = [
            _Field(
                "highestSub_indexSupported",
                "uint8_t",
                1,
                "ODA_SDO_R",
                initial=f"{entries[-1].subindex}u",
            )
        ]
        record_fields.extend(
            _application_field(
                device,
                obj,
                (obj.index, obj.subindex) in mapped_objects,
                fields,
                sdo_string_size,
            )
            for obj in entries
        )
        objects.append(
            _record(index, _application_suffix(entries), "OD_RAM", record_fields)
        )
    return objects


def _build_objects(
    device: DeviceContract,
    mapping: canopen_map.CanopenMapping,
    sdo_string_size: int,
) -> list[_Object]:
    objects = _communication_objects(mapping)
    objects.extend(_application_objects(device, mapping, sdo_string_size))
    objects.sort(key=lambda item: item.index)
    indices = [item.index for item in objects]
    if len(indices) != len(set(indices)):
        raise _error(device, "duplicate object dictionary index")
    for obj in objects:
        if obj.subentries > 0xFF:
            raise _error(
                device,
                f"object 0x{obj.index:04X} has {obj.subentries} record entries; "
                "CANopenNode supports at most 255 including subindex 0",
            )
    return objects


def _validate_options(
    device: DeviceContract,
    mapping: canopen_map.CanopenMapping,
    sdo_string_size: int,
) -> None:
    if (
        isinstance(sdo_string_size, bool)
        or not isinstance(sdo_string_size, int)
        or not 1 <= sdo_string_size <= 65535
    ):
        raise _error(device, f"SDO string size {sdo_string_size!r} is outside 1..65535")


def _field_declaration(field: _Field) -> str:
    array = f"[{field.array_size}]" if field.array_size is not None else ""
    return f"{field.c_type} {field.name}{array};"


def _storage_declarations(objects: Sequence[_Object], storage: str) -> list[str]:
    lines: list[str] = []
    for obj in objects:
        if obj.storage != storage:
            continue
        if obj.kind == "VAR":
            field = obj.fields[0]
            array = f"[{field.array_size}]" if field.array_size is not None else ""
            lines.append(f"    {field.c_type} {obj.member}{array};")
        elif obj.kind == "ARR":
            lines.append(f"    uint8_t {obj.member}_sub0;")
            lines.append(f"    {obj.element_type} {obj.member}[{obj.array_size}];")
        else:
            lines.append("    struct {")
            lines.extend(f"        {_field_declaration(field)}" for field in obj.fields)
            lines.append(f"    }} {obj.member};")
    return lines


def _render_od_header(
    device: DeviceContract,
    mapping: canopen_map.CanopenMapping,
    objects: Sequence[_Object],
) -> str:
    lines = [
        "/* Generated by tools/codegen/canopen_od.py; do not edit. */",
        f"/* Device: {device.id}, contract revision {mapping.contract_rev}. */",
        "",
        "#ifndef OD_H",
        "#define OD_H",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        "#define OD_CNT_NMT 1",
        "#define OD_CNT_EM 1",
        "#define OD_CNT_SYNC 1",
        "#define OD_CNT_SYNC_PROD 1",
        "#define OD_CNT_STORAGE 1",
        "#define OD_CNT_TIME 1",
        "#define OD_CNT_EM_PROD 1",
        "#define OD_CNT_HB_CONS 1",
        "#define OD_CNT_HB_PROD 1",
        "#define OD_CNT_SDO_SRV 1",
        "#define OD_CNT_SDO_CLI 1",
        f"#define OD_CNT_RPDO {_RPDO_COUNT}",
        f"#define OD_CNT_TPDO {len(mapping.tpdos)}",
        "",
        "#define OD_CNT_ARR_1003 16",
        "#define OD_CNT_ARR_1010 4",
        "#define OD_CNT_ARR_1011 4",
        "#define OD_CNT_ARR_1016 8",
        "",
        "typedef struct {",
    ]
    lines.extend(_storage_declarations(objects, "OD_PERSIST_COMM"))
    lines.extend(["} OD_PERSIST_COMM_t;", "", "typedef struct {"])
    lines.extend(_storage_declarations(objects, "OD_RAM"))
    lines.extend(
        [
            "} OD_RAM_t;",
            "",
            "#ifndef OD_ATTR_PERSIST_COMM",
            "#define OD_ATTR_PERSIST_COMM",
            "#endif",
            "extern OD_ATTR_PERSIST_COMM OD_PERSIST_COMM_t OD_PERSIST_COMM;",
            "",
            "#ifndef OD_ATTR_RAM",
            "#define OD_ATTR_RAM",
            "#endif",
            "extern OD_ATTR_RAM OD_RAM_t OD_RAM;",
            "",
            "#ifndef OD_ATTR_OD",
            "#define OD_ATTR_OD",
            "#endif",
            "extern OD_ATTR_OD OD_t *OD;",
            "",
        ]
    )
    for position, obj in enumerate(objects):
        lines.append(f"#define OD_ENTRY_H{obj.index:04X} &OD->list[{position}]")
        lines.append(f"#define OD_ENTRY_H{obj.name} &OD->list[{position}]")
    if not mapping.tpdos:
        lines.extend(["#define OD_ENTRY_H1800 NULL", "#define OD_ENTRY_H1A00 NULL"])
    lines.extend(
        [
            "",
            "#ifdef CO_MULTIPLE_OD",
            "#define OD_INIT_CONFIG(config) {\\",
            "    (config).CNT_NMT = OD_CNT_NMT;\\",
            "    (config).ENTRY_H1017 = OD_ENTRY_H1017;\\",
            "    (config).CNT_HB_CONS = OD_CNT_HB_CONS;\\",
            "    (config).CNT_ARR_1016 = OD_CNT_ARR_1016;\\",
            "    (config).ENTRY_H1016 = OD_ENTRY_H1016;\\",
            "    (config).CNT_EM = OD_CNT_EM;\\",
            "    (config).ENTRY_H1001 = OD_ENTRY_H1001;\\",
            "    (config).ENTRY_H1014 = OD_ENTRY_H1014;\\",
            "    (config).ENTRY_H1015 = OD_ENTRY_H1015;\\",
            "    (config).CNT_ARR_1003 = OD_CNT_ARR_1003;\\",
            "    (config).ENTRY_H1003 = OD_ENTRY_H1003;\\",
            "    (config).CNT_SDO_SRV = OD_CNT_SDO_SRV;\\",
            "    (config).ENTRY_H1200 = OD_ENTRY_H1200;\\",
            "    (config).CNT_SDO_CLI = OD_CNT_SDO_CLI;\\",
            "    (config).ENTRY_H1280 = OD_ENTRY_H1280;\\",
            "    (config).CNT_TIME = OD_CNT_TIME;\\",
            "    (config).ENTRY_H1012 = OD_ENTRY_H1012;\\",
            "    (config).CNT_SYNC = OD_CNT_SYNC;\\",
            "    (config).ENTRY_H1005 = OD_ENTRY_H1005;\\",
            "    (config).ENTRY_H1006 = OD_ENTRY_H1006;\\",
            "    (config).ENTRY_H1007 = OD_ENTRY_H1007;\\",
            "    (config).ENTRY_H1019 = OD_ENTRY_H1019;\\",
            "    (config).CNT_RPDO = OD_CNT_RPDO;\\",
            "    (config).ENTRY_H1400 = OD_ENTRY_H1400;\\",
            "    (config).ENTRY_H1600 = OD_ENTRY_H1600;\\",
            "    (config).CNT_TPDO = OD_CNT_TPDO;\\",
            "    (config).ENTRY_H1800 = OD_ENTRY_H1800;\\",
            "    (config).ENTRY_H1A00 = OD_ENTRY_H1A00;\\",
            "    (config).CNT_LEDS = 0;\\",
            "    (config).CNT_GFC = 0;\\",
            "    (config).ENTRY_H1300 = NULL;\\",
            "    (config).CNT_SRDO = 0;\\",
            "    (config).ENTRY_H1301 = NULL;\\",
            "    (config).ENTRY_H1381 = NULL;\\",
            "    (config).ENTRY_H13FE = NULL;\\",
            "    (config).ENTRY_H13FF = NULL;\\",
            "    (config).CNT_LSS_SLV = 0;\\",
            "    (config).CNT_LSS_MST = 0;\\",
            "    (config).CNT_GTWA = 0;\\",
            "    (config).CNT_TRACE = 0;\\",
            "}",
            "#endif",
            "",
            "#endif /* OD_H */",
            "",
        ]
    )
    return "\n".join(lines)


def _storage_initializers(objects: Sequence[_Object], storage: str) -> list[str]:
    lines: list[str] = []
    for obj in objects:
        if obj.storage != storage:
            continue
        if obj.kind == "VAR":
            initial = obj.fields[0].initial
            if initial is not None:
                lines.append(f"    .{obj.member} = {initial},")
        elif obj.kind == "ARR":
            initial = obj.fields[0].initial
            if initial is not None:
                lines.append(f"    .{obj.member}_sub0 = {initial},")
            if obj.array_initial is not None:
                lines.append(f"    .{obj.member} = {{{', '.join(obj.array_initial)}}},")
        else:
            initializers = [field for field in obj.fields if field.initial is not None]
            if initializers:
                lines.append(f"    .{obj.member} = {{")
                lines.extend(
                    f"        .{field.name} = {field.initial}," for field in initializers
                )
                lines.append("    },")
    return lines


def _render_storage(
    objects: Sequence[_Object], storage: str, type_name: str, attribute: str
) -> list[str]:
    lines = [f"OD_ATTR_{attribute} {type_name} {storage} = {{"]
    lines.extend(_storage_initializers(objects, storage))
    lines.extend(["};", ""])
    return lines


def _render_od_object_definitions(objects: Sequence[_Object]) -> list[str]:
    lines = ["typedef struct {"]
    for obj in objects:
        if obj.kind == "REC":
            lines.append(f"    OD_obj_record_t {obj.od_member}[{len(obj.fields)}];")
        elif obj.kind == "ARR":
            lines.append(f"    OD_obj_array_t {obj.od_member};")
        else:
            lines.append(f"    OD_obj_var_t {obj.od_member};")
    lines.extend(["} ODObjs_t;", "", "static CO_PROGMEM ODObjs_t ODObjs = {"])

    for obj in objects:
        if obj.kind == "VAR":
            field = obj.fields[0]
            lines.extend(
                [
                    f"    .{obj.od_member} = {{",
                    f"        .dataOrig = &{obj.storage}.{obj.member},",
                    f"        .attribute = {field.attribute},",
                    f"        .dataLength = {field.size}",
                    "    },",
                ]
            )
        elif obj.kind == "ARR":
            sub0 = obj.fields[0]
            data_orig0 = f"&{obj.storage}.{obj.member}_sub0" if obj.storage else "NULL"
            data_orig = f"&{obj.storage}.{obj.member}[0]" if obj.storage else "NULL"
            lines.extend(
                [
                    f"    .{obj.od_member} = {{",
                    f"        .dataOrig0 = {data_orig0},",
                    f"        .dataOrig = {data_orig},",
                    f"        .attribute0 = {sub0.attribute},",
                    f"        .attribute = {obj.element_attribute},",
                    f"        .dataElementLength = {obj.element_size},",
                    f"        .dataElementSizeof = sizeof({obj.element_type})",
                    "    },",
                ]
            )
        else:
            lines.append(f"    .{obj.od_member} = {{")
            for field in obj.fields:
                lines.extend(
                    [
                        "        {",
                        f"            .dataOrig = &{obj.storage}.{obj.member}.{field.name},",
                        f"            .subIndex = {field.subindex},",
                        f"            .attribute = {field.attribute},",
                        f"            .dataLength = {field.size}",
                        "        },",
                    ]
                )
            lines.append("    },")
    lines.extend(["};", ""])
    return lines


def _render_od_source(
    device: DeviceContract,
    mapping: canopen_map.CanopenMapping,
    objects: Sequence[_Object],
) -> str:
    lines = [
        "/* Generated by tools/codegen/canopen_od.py; do not edit. */",
        f"/* Device: {device.id}, contract revision {mapping.contract_rev}. */",
        "",
        "#define OD_DEFINITION",
        '#include "301/CO_ODinterface.h"',
        '#include "OD.h"',
        "",
        "#if CO_VERSION_MAJOR < 4",
        "#error This object dictionary requires CANopenNode V4 or above",
        "#endif",
        "",
    ]
    lines.extend(_render_storage(objects, "OD_PERSIST_COMM", "OD_PERSIST_COMM_t", "PERSIST_COMM"))
    lines.extend(_render_storage(objects, "OD_RAM", "OD_RAM_t", "RAM"))
    lines.extend(_render_od_object_definitions(objects))
    lines.extend(["static OD_ATTR_OD OD_entry_t ODList[] = {"])
    for obj in objects:
        lines.append(
            f"    {{0x{obj.index:04X}, 0x{obj.subentries:02X}, ODT_{obj.kind}, "
            f"&ODObjs.{obj.od_member}, NULL}},"
        )
    lines.extend(
        [
            "    {0x0000, 0x00, 0, NULL, NULL}",
            "};",
            "",
            "static OD_t _OD = {",
            "    (sizeof(ODList) / sizeof(ODList[0])) - 1,",
            "    &ODList[0]",
            "};",
            "",
            "OD_t *OD = &_OD;",
            "",
        ]
    )
    return "\n".join(lines)


def _group_prefix(prefix: str, entries: Sequence[canopen_map.ObjectEntry]) -> str:
    first = entries[0]
    if first.kind == "identity":
        return f"{prefix}_IDENTITY"
    if first.kind == "state":
        return f"{prefix}_ENTITY_{_macro(first.entity)}_STATE"
    if first.kind == "command":
        return f"{prefix}_COMMAND_{_macro(first.wire_name)}"
    if first.kind == "event":
        return f"{prefix}_ENTITY_{_macro(first.entity)}_EVENT"
    if first.kind == "fifo":
        return f"{prefix}_EVENT_FIFO"
    if first.kind == "parameter":
        return f"{prefix}_PARAMETER_{_macro(first.wire_name)}"
    return f"{prefix}_{_macro(first.name)}"


def _render_index_header(
    device: DeviceContract,
    mapping: canopen_map.CanopenMapping,
    sdo_string_size: int,
) -> str:
    prefix = f"HQ_CONTRACT_{_macro(device.id)}_CANOPEN"
    guard = f"{prefix}_H"
    lines = [
        "/* Generated by tools/codegen/canopen_od.py; do not edit. */",
        "",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        f"#define {prefix}_DEFAULT_NODE_ID {DEFAULT_NODE_ID}u",
        f"#define {prefix}_CONTRACT_REV 0x{mapping.contract_rev}u",
        f"#define {prefix}_VENDOR_ID {_hex(mapping.vendor_id)}",
        f"#define {prefix}_PRODUCT_CODE {_hex(mapping.product_code)}",
        f"#define {prefix}_TPDO_COUNT {len(mapping.tpdos)}u",
        f"#define {prefix}_SDO_STRING_SIZE {sdo_string_size}u",
        "",
    ]
    grouped: dict[int, list[canopen_map.ObjectEntry]] = {}
    for obj in mapping.objects:
        grouped.setdefault(obj.index, []).append(obj)
    for index, entries in sorted(grouped.items()):
        entries.sort(key=lambda item: item.subindex)
        group = _group_prefix(prefix, entries)
        lines.append(f"#define {group}_INDEX 0x{index:04X}u")
        for obj in entries:
            if obj.kind in {"device", "parameter"}:
                subindex_prefix = group
            else:
                subindex_prefix = f"{group}_{_macro(obj.member or obj.name)}"
            lines.append(f"#define {subindex_prefix}_SUBINDEX {obj.subindex}u")
        lines.append("")

    for event in mapping.events:
        event_prefix = f"{prefix}_ENTITY_{_macro(event.entity)}_EVENT_{_macro(event.id)}"
        lines.append(f"#define {event_prefix}_CODE {event.code}u")
        for field in event.data:
            lines.append(f"#define {event_prefix}_{_macro(field.id)}_OFFSET {field.offset}u")
            lines.append(f"#define {event_prefix}_{_macro(field.id)}_SIZE {field.size}u")
        lines.append("")

    seen_entities: set[str] = set()
    for tpdo in mapping.tpdos:
        entry_base = f"{prefix}_ENTITY_{_macro(tpdo.entity)}_TPDO"
        if tpdo.event_fifo:
            entry_base = tpdo_prefix = f"{prefix}_EVENT_FIFO_TPDO"
        tpdo_prefix = entry_base
        if tpdo.entity in seen_entities:
            # A second TPDO of one entity is named after its first field.
            member = _macro(tpdo.entries[0].object.member)
            tpdo_prefix = f"{prefix}_ENTITY_{_macro(tpdo.entity)}_{member}_TPDO"
        seen_entities.add(tpdo.entity)
        lines.extend(
            [
                f"#define {tpdo_prefix}_NUMBER {tpdo.number}u",
                f"#define {tpdo_prefix}_COMMUNICATION_INDEX 0x{tpdo.communication_index:04X}u",
                f"#define {tpdo_prefix}_MAPPING_INDEX 0x{tpdo.mapping_index:04X}u",
                f"#define {tpdo_prefix}_COB_ID_BASE {_hex(tpdo.cob_id, 3)}",
                f"#define {tpdo_prefix}_SIZE {tpdo.size}u",
            ]
        )
        for entry in tpdo.entries:
            entry_prefix = f"{entry_base}_{_macro(entry.object.member)}"
            lines.append(f"#define {entry_prefix}_OFFSET {entry.offset}u")
            lines.append(f"#define {entry_prefix}_SIZE {entry.object.size}u")
        lines.append("")

    lines.extend([f"#endif /* {guard} */", ""])
    return "\n".join(lines)


def render_object_dictionary(
    device: DeviceContract,
    *,
    sdo_string_size: int = DEFAULT_SDO_STRING_SIZE,
) -> dict[str, str]:
    """Return ``OD.c``, ``OD.h`` and the contract index header contents."""

    mapping = canopen_map.map_device(device)
    _validate_options(device, mapping, sdo_string_size)
    objects = _build_objects(device, mapping, sdo_string_size)
    return {
        "OD.c": _render_od_source(device, mapping, objects),
        "OD.h": _render_od_header(device, mapping, objects),
        canopen_header_name(device): _render_index_header(device, mapping, sdo_string_size),
    }


def write_documents(out_dir: Path, documents: Mapping[str, str]) -> list[Path]:
    """Write rendered documents and return their paths in mapping order."""

    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    for name, content in documents.items():
        path = out_dir / name
        path.write_text(content, encoding="utf-8")
        written.append(path)
    return written


def write_object_dictionary(
    device: DeviceContract,
    out_dir: Path,
    *,
    sdo_string_size: int = DEFAULT_SDO_STRING_SIZE,
) -> list[Path]:
    """Generate and write one device's complete CANopenNode dictionary."""

    return write_documents(
        out_dir,
        render_object_dictionary(
            device,
            sdo_string_size=sdo_string_size,
        ),
    )
