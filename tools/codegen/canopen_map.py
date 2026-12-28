"""Deterministic CANopen application-object and TPDO mapping.

The input is a validated :class:`contract.DeviceContract`.  Entity, command and
parameter indices are derived from declaration order; no product-specific
object dictionary indices are needed.  The rules are documented in
``docs/CAN.md``.
"""

from __future__ import annotations

import hashlib
from dataclasses import dataclass
from typing import Sequence

from contract import (
    DEFAULT_TPDO_EVENT_TIMER_MS,
    Command,
    ContractError,
    DeviceContract,
    Entity,
    Event,
    GAME_COMMAND_ID,
    IMPLICIT_COMMAND_IDS,
    RESET_COMMAND_ID,
    ValueField,
)

STATE_BASE = 0x2100
COMMAND_BASE = 0x2200
PARAMETER_BASE = 0x2300
EVENT_BASE = 0x2400
IDENTITY_INDEX = 0x1018
LIVENESS_TIMEOUT_INDEX = 0x2000
GAME_ACTIVE_INDEX = 0x2001
FAILSAFE_INDEX = 0x2002
RESET_INDEX = 0x2003
#: The event FIFO of a device with events: the oldest unacknowledged record,
#: the acknowledge object and the two values of the FIFO TPDO.
EVENT_FIFO_INDEX = 0x2004
#: Implicit device commands that are invoked through a device object instead of
#: a command record. ``configure`` has neither: it writes a parameter object.
IMPLICIT_COMMAND_INDICES = {
    GAME_COMMAND_ID: GAME_ACTIVE_INDEX,
    RESET_COMMAND_ID: RESET_INDEX,
}

TPDO_COMMUNICATION_BASE = 0x1800
TPDO_MAPPING_BASE = 0x1A00
DEFAULT_TPDO_COB_IDS = (0x180, 0x280, 0x380, 0x480)
#: Inclusive ranges of TPDO COB-ID *bases* that are never allowed: NMT/zero,
#: SYNC and EMCY, the RPDO1 command frames the gateway transmits, both SDO
#: ranges, and the heartbeat/LSS range.
RESERVED_COB_ID_BASE_RANGES = (
    (0x000, 0x000, "0x000 (NMT)"),
    (0x080, 0x0FF, "SYNC/EMCY"),
    (0x200, 0x27F, "RPDO1 command frames"),
    (0x580, 0x67F, "SDO"),
    (0x700, 0x7FF, "heartbeat/LSS"),
)
MAX_TPDO_SIZE = 8
#: Most TPDOs of entities the gateway decodes (``HQ_INTEGRATION_ENTITIES_MAX``);
#: the TPDO of the event FIFO is handled apart and does not count.
MAX_ENTITY_TPDOS = 8
#: State document member of a CAN child that no entity may take as its id.
EVENTS_LOST_MEMBER = "events_lost"
#: Data bytes of an event record that travels in a TPDO beside ``seq`` and
#: ``code`` (an entity without state).
EVENT_DATA_SIZE = 6
#: Data bytes of an event record that is read by SDO (an entity with state).
EVENT_RECORD_DATA_SIZE = 8
#: Longest RFID uid on CAN, in raw bytes.
UID_MAX_LENGTH = 7
#: A uid on CAN: one length byte and :data:`UID_MAX_LENGTH` data bytes.
UID_WIRE_SIZE = 1 + UID_MAX_LENGTH
MAX_ITEMS_PER_INDEX_RANGE = 0x100
MAX_SUBINDEX = 0xFF


@dataclass(frozen=True)
class ObjectEntry:
    """One scalar or array subobject in the CANopen object dictionary."""

    index: int
    subindex: int
    name: str
    data_type: str
    size: int | None
    access: str
    kind: str
    entity: str = ""
    wire_name: str = ""
    member: str = ""


@dataclass(frozen=True)
class EventField:
    """One field in an event's data area; ``offset`` is relative to that area."""

    id: str
    data_type: str
    size: int
    offset: int


@dataclass(frozen=True)
class EventMapping:
    """The numeric code and data layout of one declared event."""

    index: int
    entity: str
    id: str
    code: int
    data: tuple[EventField, ...]


@dataclass(frozen=True)
class TPDOEntry:
    """One object mapped at a byte offset in a TPDO payload."""

    object: ObjectEntry
    offset: int


@dataclass(frozen=True)
class TPDO:
    """One transmit PDO and its packed payload layout.

    ``entity`` is empty for the device TPDO of the event FIFO.
    """

    entity: str
    number: int
    cob_id: int
    entries: tuple[TPDOEntry, ...]
    size: int

    @property
    def communication_index(self) -> int:
        return TPDO_COMMUNICATION_BASE + self.number - 1

    @property
    def mapping_index(self) -> int:
        return TPDO_MAPPING_BASE + self.number - 1

    @property
    def event_fifo(self) -> bool:
        return not self.entity


@dataclass(frozen=True)
class CanopenMapping:
    """Complete deterministic mapping of one device contract."""

    contract_rev: str
    vendor_id: int
    product_code: int
    tpdo_event_timer_ms: int
    objects: tuple[ObjectEntry, ...]
    events: tuple[EventMapping, ...]
    tpdos: tuple[TPDO, ...]

    @property
    def revision_number(self) -> int:
        return int(self.contract_rev, 16)


def _commands(device: DeviceContract) -> tuple[Command, ...]:
    device_commands = tuple(
        command
        for command in device.commands
        if command.entity or command.id not in IMPLICIT_COMMAND_IDS
    )
    return device_commands + tuple(
        command for entity in device.entities for command in entity.commands
    )


def _parameters(
    device: DeviceContract,
) -> tuple[tuple[Entity | None, ValueField], ...]:
    return tuple(
        [(None, parameter) for parameter in device.parameters]
        + [
            (entity, parameter)
            for entity in device.entities
            for parameter in entity.parameters
        ]
    )


def _event_definitions(entity: Entity) -> tuple[Event, ...]:
    if len(entity.event_definitions) == len(entity.events):
        return entity.event_definitions
    return tuple(Event(id=event_id) for event_id in entity.events)


def _field_spec(field: ValueField, string_size: int | None) -> tuple[str, int | None]:
    if field.type == "bool":
        return "boolean", 1
    if field.type == "uint":
        return "uint32", 4
    if field.type == "int":
        return "int32", 4
    if field.type == "float":
        return "float32", 4
    if field.type == "enum":
        count = len(field.values)
        if count <= 0x100:
            return "uint8", 1
        if count <= 0x10000:
            return "uint16", 2
        return "uint32", 4
    if field.type == "string":
        return "visible_string", string_size
    raise ValueError(f"unsupported contract value type {field.type!r}")


def is_uid(field: ValueField) -> bool:
    """Whether a state or event field is the uid, which travels as raw bytes."""

    return field.type == "string" and field.id == "uid"


def _wire_spec(field: ValueField, string_size: int | None) -> tuple[str, int | None]:
    """Type and width of a state or event field in the object dictionary."""

    if is_uid(field):
        return "octet_string", UID_WIRE_SIZE
    return _field_spec(field, string_size)


def _event_data_size(entity: Entity) -> int:
    return EVENT_RECORD_DATA_SIZE if entity.state else EVENT_DATA_SIZE


def _state_tpdo_groups(entity: Entity) -> list[list[int]]:
    """Positions of the state fields of each TPDO of one entity.

    The uid fills a whole TPDO, so it gets its own after the other fields.
    """

    others = [n for n, field in enumerate(entity.state) if not is_uid(field)]
    uids = [n for n, field in enumerate(entity.state) if is_uid(field)]
    return [group for group in (others, uids) if group]


def _extra_cob_ids(device: DeviceContract) -> tuple[int, ...]:
    config = device.canopen
    return tuple(config.extra_tpdo_cob_ids) if config is not None else ()


def _source(device: DeviceContract) -> str:
    return str(device.source) if device.source is not None else device.id


def validate_cob_id_bases(bases: Sequence[int]) -> list[str]:
    """Return the problems of a list of TPDO COB-ID bases, without a source prefix.

    The only place that decides which bases are acceptable; the object
    dictionary and gateway table generators both reach it through
    :func:`validate_mapping`.
    """

    problems: list[str] = []
    seen: set[int] = set()
    for base in bases:
        if isinstance(base, bool) or not isinstance(base, int) or not 0 <= base <= 0x7FF:
            problems.append(f"TPDO COB-ID base {base!r} is not an 11-bit CAN identifier")
            continue
        reserved = next(
            (name for low, high, name in RESERVED_COB_ID_BASE_RANGES if low <= base <= high),
            None,
        )
        if reserved is not None:
            problems.append(
                f"TPDO COB-ID base 0x{base:03X} is in a reserved range ({reserved})"
            )
        elif base & 0x7F:
            problems.append(
                f"TPDO COB-ID base 0x{base:03X} is not node-ID aligned "
                "(a multiple of 0x80 is required)"
            )
        elif base in seen:
            problems.append(f"TPDO COB-ID base 0x{base:03X} is used twice")
        seen.add(base)
    return problems


def validate_mapping(device: DeviceContract) -> list[str]:
    """Return all CANopen mapping violations; an empty list means the contract fits."""

    errors: list[str] = []

    def error(message: str) -> None:
        errors.append(f"{_source(device)}: CANopen: {message}")

    commands = _commands(device)
    parameters = _parameters(device)
    if len(device.entities) > MAX_ITEMS_PER_INDEX_RANGE:
        error(
            f"{len(device.entities)} entities exceed the 256-entity state/event index range"
        )
    if len(commands) > MAX_ITEMS_PER_INDEX_RANGE:
        error(f"{len(commands)} commands exceed the 256-command index range")
    if len(parameters) > MAX_ITEMS_PER_INDEX_RANGE:
        error(f"{len(parameters)} parameters exceed the 256-parameter index range")

    tpdo_count = 0
    for entity in device.entities:
        where = f"entity '{entity.id}'"
        if len(entity.state) > MAX_SUBINDEX:
            error(f"{where} has {len(entity.state)} state fields; at most 255 fit")
        state_size = 0
        for field in entity.state:
            if field.type == "string" and field.id != "uid":
                error(
                    f"{where} state '{field.id}' is a string; only 'uid' string state "
                    f"(up to {UID_MAX_LENGTH} bytes) can be mapped"
                )
                continue
            if is_uid(field):
                continue
            _data_type, size = _field_spec(field, None)
            state_size += size or 0
        if len(entity.events) > MAX_SUBINDEX:
            error(f"{where} has {len(entity.events)} events; at most 255 codes fit")
        for event in _event_definitions(entity):
            event_size = 0
            for field in event.data:
                _data_type, size = _wire_spec(field, EVENT_DATA_SIZE)
                event_size += size or 0
            if event_size > _event_data_size(entity):
                error(
                    f"{where} event '{event.id}' needs {event_size} data bytes; "
                    f"the event record provides at most {_event_data_size(entity)}"
                )
        if entity.state:
            tpdo_count += len(_state_tpdo_groups(entity))
            if state_size > MAX_TPDO_SIZE:
                error(
                    f"{where} state needs {state_size} TPDO bytes; "
                    f"the maximum is {MAX_TPDO_SIZE}"
                )
        elif entity.events:
            tpdo_count += 1

    for entity in device.entities:
        if entity.id == EVENTS_LOST_MEMBER:
            error(
                f"entity id '{EVENTS_LOST_MEMBER}' is taken by the event FIFO "
                "overflow counter in the state document"
            )
    if tpdo_count > MAX_ENTITY_TPDOS:
        error(
            f"entities need {tpdo_count} TPDOs; the gateway decodes at most "
            f"{MAX_ENTITY_TPDOS}"
        )
    if any(entity.events for entity in device.entities):
        tpdo_count += 1  # the event FIFO

    for command in commands:
        if len(command.params) + 1 > MAX_SUBINDEX:
            error(
                f"command '{command.wire_name}' has {len(command.params)} parameters; "
                "at most 254 fit beside its trigger"
            )

    extras = _extra_cob_ids(device)
    needed = max(0, tpdo_count - len(DEFAULT_TPDO_COB_IDS))
    if len(extras) < needed:
        error(
            f"mapping needs {tpdo_count} TPDOs but only {len(DEFAULT_TPDO_COB_IDS)} "
            f"default COB-IDs are configured; provide {needed} COB-ID base(s) "
            "in canopen.extra_tpdo_cob_ids"
        )
    for problem in validate_cob_id_bases(DEFAULT_TPDO_COB_IDS + extras):
        error(problem)
    return errors


def _object(
    index: int,
    subindex: int,
    name: str,
    field: ValueField,
    *,
    string_size: int | None,
    access: str,
    kind: str,
    entity: str = "",
    wire_name: str = "",
    member: str = "",
) -> ObjectEntry:
    spec = _wire_spec if kind == "state" else _field_spec
    data_type, size = spec(field, string_size)
    return ObjectEntry(
        index=index,
        subindex=subindex,
        name=name,
        data_type=data_type,
        size=size,
        access=access,
        kind=kind,
        entity=entity,
        wire_name=wire_name,
        member=member,
    )


def _fixed_object(
    index: int,
    name: str,
    data_type: str,
    size: int,
    access: str,
    kind: str,
    subindex: int = 1,
    *,
    entity: str = "",
    wire_name: str = "",
    member: str = "",
) -> ObjectEntry:
    return ObjectEntry(
        index,
        subindex,
        name,
        data_type,
        size,
        access,
        kind,
        entity=entity,
        wire_name=wire_name,
        member=member,
    )


def _event_fifo_objects() -> list[ObjectEntry]:
    """Objects of the event FIFO; the last two are the ones its TPDO maps."""

    layout = (
        ("seq", "uint32", 4, "ro"),
        ("entity", "uint8", 1, "ro"),
        ("code", "uint8", 1, "ro"),
        ("length", "uint8", 1, "ro"),
        ("data", "octet_string", EVENT_RECORD_DATA_SIZE, "ro"),
        ("ack", "uint32", 4, "wo"),
        ("newest", "uint32", 4, "ro"),
        ("lost", "uint16", 2, "ro"),
    )
    return [
        _fixed_object(
            EVENT_FIFO_INDEX,
            f"event_fifo.{member}",
            data_type,
            size,
            access,
            "fifo",
            subindex=subindex,
            member=member,
        )
        for subindex, (member, data_type, size, access) in enumerate(layout, start=1)
    ]


def default_product_code(device_id: str) -> int:
    """Product code of a contract without an override: a hash of its identifier.

    It names the product, so it stays the same when the contract is edited; the
    revision number tells the versions of one product apart.
    """

    return int(hashlib.sha256(device_id.encode("utf-8")).hexdigest()[:8], 16)


def map_device(device: DeviceContract) -> CanopenMapping:
    """Map ``device`` or raise :class:`ContractError` with every fitting violation.

    The COB-ID bases of TPDO5 onwards come from ``canopen.extra_tpdo_cob_ids``.
    The node ID is deliberately left to the object-dictionary generator.
    """

    errors = validate_mapping(device)
    if errors:
        raise ContractError("\n".join(errors))

    config = device.canopen
    vendor_id = config.vendor_id if config is not None else 0
    product_code = (
        config.product_code
        if config is not None and config.product_code is not None
        else default_product_code(device.id)
    )
    objects: list[ObjectEntry] = [
        _fixed_object(IDENTITY_INDEX, "vendor_id", "uint32", 4, "ro", "identity"),
        _fixed_object(
            IDENTITY_INDEX, "product_code", "uint32", 4, "ro", "identity", subindex=2
        ),
        _fixed_object(
            IDENTITY_INDEX, "revision_number", "uint32", 4, "ro", "identity", subindex=3
        ),
        _fixed_object(
            IDENTITY_INDEX, "serial_number", "uint32", 4, "ro", "identity", subindex=4
        ),
        _fixed_object(
            LIVENESS_TIMEOUT_INDEX, "liveness_timeout", "uint32", 4, "rw", "device"
        ),
        _fixed_object(GAME_ACTIVE_INDEX, "game_active", "boolean", 1, "rw", "device"),
        _fixed_object(FAILSAFE_INDEX, "failsafe", "boolean", 1, "ro", "device"),
        _fixed_object(RESET_INDEX, "reset", "uint8", 1, "wo", "device"),
    ]
    events: list[EventMapping] = []
    tpdos: list[TPDO] = []
    cob_ids = DEFAULT_TPDO_COB_IDS + _extra_cob_ids(device)

    for entity_index, entity in enumerate(device.entities):
        state_index = STATE_BASE + entity_index
        state_objects = [
            _object(
                state_index,
                subindex,
                f"{entity.id}.{field.id}",
                field,
                string_size=None,
                access="ro",
                kind="state",
                entity=entity.id,
                wire_name=f"{entity.id}.{field.id}",
                member=field.id,
            )
            for subindex, field in enumerate(entity.state, start=1)
        ]
        objects.extend(state_objects)

        event_index = EVENT_BASE + entity_index
        event_objects: list[ObjectEntry] = []
        if entity.events:
            event_objects = [
                _fixed_object(
                    event_index,
                    f"{entity.id}.event.seq",
                    "uint8",
                    1,
                    "ro",
                    "event",
                    entity=entity.id,
                    wire_name=f"{entity.id}.event",
                    member="seq",
                ),
                _fixed_object(
                    event_index,
                    f"{entity.id}.event.code",
                    "uint8",
                    1,
                    "ro",
                    "event",
                    subindex=2,
                    entity=entity.id,
                    wire_name=f"{entity.id}.event",
                    member="code",
                ),
                _fixed_object(
                    event_index,
                    f"{entity.id}.event.data",
                    "octet_string",
                    _event_data_size(entity),
                    "ro",
                    "event",
                    subindex=3,
                    entity=entity.id,
                    wire_name=f"{entity.id}.event",
                    member="data",
                ),
            ]
            objects.extend(event_objects)

        for code, event in enumerate(_event_definitions(entity), start=1):
            fields: list[EventField] = []
            offset = 0
            for field in event.data:
                data_type, size = _wire_spec(field, EVENT_DATA_SIZE)
                fields.append(EventField(field.id, data_type, size or 0, offset))
                offset += size or 0
            events.append(EventMapping(event_index, entity.id, event.id, code, tuple(fields)))

        if state_objects:
            for group in _state_tpdo_groups(entity):
                entries: list[TPDOEntry] = []
                offset = 0
                for state_object in (state_objects[position] for position in group):
                    entries.append(TPDOEntry(state_object, offset))
                    offset += state_object.size or 0
                tpdos.append(
                    TPDO(
                        entity.id,
                        len(tpdos) + 1,
                        cob_ids[len(tpdos)],
                        tuple(entries),
                        offset,
                    )
                )
        elif event_objects:
            entries = [
                TPDOEntry(event_objects[0], 0),
                TPDOEntry(event_objects[1], 1),
                TPDOEntry(event_objects[2], 2),
            ]
            tpdos.append(
                TPDO(entity.id, len(tpdos) + 1, cob_ids[len(tpdos)], tuple(entries), 8)
            )

    if events:
        fifo = _event_fifo_objects()
        objects.extend(fifo)
        newest, lost = fifo[-2:]
        tpdos.append(
            TPDO(
                "",
                len(tpdos) + 1,
                cob_ids[len(tpdos)],
                (TPDOEntry(newest, 0), TPDOEntry(lost, newest.size or 0)),
                (newest.size or 0) + (lost.size or 0),
            )
        )

    for command_index, command in enumerate(_commands(device)):
        index = COMMAND_BASE + command_index
        objects.append(
            _fixed_object(
                index,
                f"{command.wire_name}.trigger",
                "uint8",
                1,
                "wo",
                "command",
                entity=command.entity,
                wire_name=command.wire_name,
                member="trigger",
            )
        )
        for subindex, field in enumerate(command.params, start=2):
            objects.append(
                _object(
                    index,
                    subindex,
                    f"{command.wire_name}.{field.id}",
                    field,
                    string_size=None,
                    access="wo",
                    kind="command",
                    entity=command.entity,
                    wire_name=command.wire_name,
                    member=field.id,
                )
            )

    for parameter_index, (entity, field) in enumerate(_parameters(device)):
        wire_name = f"{entity.id}.{field.id}" if entity is not None else field.id
        objects.append(
            _object(
                PARAMETER_BASE + parameter_index,
                1,
                wire_name,
                field,
                string_size=None,
                access="rw",
                kind="parameter",
                entity=entity.id if entity is not None else "",
                wire_name=wire_name,
                member=field.id,
            )
        )

    objects.sort(key=lambda item: (item.index, item.subindex, item.name))
    return CanopenMapping(
        contract_rev=device.contract_rev,
        vendor_id=vendor_id,
        product_code=product_code,
        tpdo_event_timer_ms=(
            config.tpdo_event_timer_ms
            if config is not None
            else DEFAULT_TPDO_EVENT_TIMER_MS
        ),
        objects=tuple(objects),
        events=tuple(events),
        tpdos=tuple(tpdos),
    )
