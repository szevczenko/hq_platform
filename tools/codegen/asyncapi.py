"""MQTT contract (AsyncAPI 3): loading, validation and topic extraction.

``contracts/mqtt.asyncapi.yaml`` describes the broker-facing interface of the
platform: the topic templates of the ``hq/v1/<site_id>/...`` namespace, the
quality of service and the retention of every topic, and the JSON payloads.

The document is an AsyncAPI 3.0 document with two hq extensions per channel
(``x-hq-qos`` and ``x-hq-retained``), so the firmware-relevant facts live in the
contract instead of in the C code; a channel that only survives for an existing
consumer carries the standard ``deprecated: true``. This module validates the
structure the generator relies on and turns every channel into a :class:`Topic`.

The format and the topic namespace are documented in ``docs/CONTRACTS.md``.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Mapping

from contract import ContractError, MQTT_CONTRACT_PATH, load_yaml

#: Topic namespace of the contract; every address starts with it.
TOPIC_PREFIX = "hq/v1/"

#: Core topics of contract v1 (03-protokoly-i-kontrakty.md, section 5). The
#: validator fails when one of them disappears from the document: a consumer
#: that relies on the topic must not lose it silently.
REQUIRED_ADDRESSES = (
    "hq/v1/{site_id}/{device_id}/availability",
    "hq/v1/{site_id}/{device_id}/meta",
    "hq/v1/{site_id}/{device_id}/state",
    "hq/v1/{site_id}/{device_id}/event",
    "hq/v1/{site_id}/{device_id}/cmd/{name}",
    "hq/v1/{site_id}/{device_id}/cmd/{name}/res",
    "hq/v1/{site_id}/{device_id}/health",
    "hq/v1/{site_id}/{room_id}/gm/heartbeat",
)

_PLACEHOLDER = re.compile(r"\{([a-z][a-z0-9_]*)\}")
_CHANNEL_REF = "#/channels/"
_MESSAGE_REF = "#/components/messages/"
_PARAMETER_REF = "#/components/parameters/"
_SCHEMA_REF = "#/components/schemas/"


@dataclass(frozen=True)
class Topic:
    """One channel of the MQTT contract."""

    key: str
    address: str
    description: str
    qos: int
    retained: bool
    messages: tuple[str, ...]
    deprecated: bool = False

    @property
    def placeholders(self) -> tuple[str, ...]:
        return tuple(_PLACEHOLDER.findall(self.address))


@dataclass(frozen=True)
class MqttContract:
    """A validated MQTT contract."""

    spec_version: str
    version: str
    title: str
    topics: tuple[Topic, ...]
    source: Path | None = None


def load_mqtt_contract(path: Path | None = None) -> MqttContract:
    """Load and validate the MQTT contract."""

    contract_path = Path(path) if path is not None else MQTT_CONTRACT_PATH
    document = load_yaml(contract_path)
    return parse_mqtt_contract(document, source=contract_path)


def parse_mqtt_contract(document: Any, source: Path | str) -> MqttContract:
    """Validate ``document`` and build the :class:`MqttContract` model."""

    errors = validate_mqtt_document(document, source)
    if errors:
        raise ContractError("\n".join(errors))
    return _build_contract(document, Path(source))


def validate_mqtt_document(document: Any, source: Path | str) -> list[str]:
    """Return every problem of the MQTT contract document (empty when valid)."""

    if not isinstance(document, Mapping):
        return [f"{source}: the document must be a mapping"]

    errors: list[str] = []

    version = document.get("asyncapi")
    if not isinstance(version, str) or not version.startswith("3."):
        errors.append(f"{source}: 'asyncapi' must be an AsyncAPI 3 version string, got {version!r}")

    info = document.get("info")
    if not isinstance(info, Mapping):
        errors.append(f"{source}: 'info' is required")
    else:
        for member in ("title", "version"):
            if not isinstance(info.get(member), str) or not info.get(member):
                errors.append(f"{source}: info.{member} is required")

    channels = document.get("channels")
    if not isinstance(channels, Mapping) or not channels:
        errors.append(f"{source}: 'channels' must be a non-empty mapping")
        return errors

    components = document.get("components")
    messages = components.get("messages", {}) if isinstance(components, Mapping) else {}
    parameters = components.get("parameters", {}) if isinstance(components, Mapping) else {}
    schemas = components.get("schemas", {}) if isinstance(components, Mapping) else {}
    if not isinstance(messages, Mapping) or not messages:
        errors.append(f"{source}: components.messages must be a non-empty mapping")
        messages = {}
    if not isinstance(parameters, Mapping) or not parameters:
        errors.append(f"{source}: components.parameters must be a non-empty mapping")
        parameters = {}
    if not isinstance(schemas, Mapping) or not schemas:
        errors.append(f"{source}: components.schemas must be a non-empty mapping")
        schemas = {}
    else:
        errors.extend(_payload_errors(messages, schemas, source))

    addresses: list[str] = []
    for key, channel in channels.items():
        where = f"{source}: channel '{key}'"
        if not isinstance(channel, Mapping):
            errors.append(f"{where}: must be a mapping")
            continue

        address = channel.get("address")
        if not isinstance(address, str) or not address:
            errors.append(f"{where}: 'address' is required")
            continue
        addresses.append(address)
        if not address.startswith(TOPIC_PREFIX):
            errors.append(f"{where}: address '{address}' must start with '{TOPIC_PREFIX}'")

        qos = channel.get("x-hq-qos")
        if qos not in (0, 1, 2) or isinstance(qos, bool):
            errors.append(f"{where}: x-hq-qos must be 0, 1 or 2, got {qos!r}")
        if not isinstance(channel.get("x-hq-retained"), bool):
            errors.append(f"{where}: x-hq-retained must be a boolean")
        if not isinstance(channel.get("deprecated", False), bool):
            errors.append(f"{where}: 'deprecated' must be a boolean")

        errors.extend(_reference_errors(channel.get("messages"), where, "messages", _MESSAGE_REF, messages))
        errors.extend(_parameter_errors(channel, address, where, parameters))

    operations = document.get("operations")
    if not isinstance(operations, Mapping) or not operations:
        errors.append(f"{source}: 'operations' must be a non-empty mapping")
        operations = {}
    used_channels: set[str] = set()
    for key, operation in operations.items():
        where = f"{source}: operation '{key}'"
        if not isinstance(operation, Mapping):
            errors.append(f"{where}: must be a mapping")
            continue
        if operation.get("action") not in ("send", "receive"):
            errors.append(f"{where}: 'action' must be 'send' or 'receive'")
        channel_ref = operation.get("channel")
        target = channel_ref.get("$ref") if isinstance(channel_ref, Mapping) else None
        if not isinstance(target, str) or not target.startswith(_CHANNEL_REF):
            errors.append(f"{where}: 'channel' must reference '#/channels/<key>'")
            continue
        channel_key = target[len(_CHANNEL_REF):]
        if channel_key not in channels:
            errors.append(f"{where}: references the unknown channel '{channel_key}'")
        else:
            used_channels.add(channel_key)

    for key in channels:
        if key not in used_channels:
            errors.append(f"{source}: channel '{key}' is not used by any operation")

    for address in REQUIRED_ADDRESSES:
        if address not in addresses:
            errors.append(f"{source}: the required topic '{address}' is missing")

    return errors


def _payload_errors(
    messages: Mapping[str, Any], schemas: Mapping[str, Any], source: Path | str
) -> list[str]:
    """Every message names the payload schema it carries."""

    errors = []
    for name, message in messages.items():
        where = f"{source}: message '{name}'"
        if not isinstance(message, Mapping):
            errors.append(f"{where}: must be a mapping")
            continue
        payload = message.get("payload")
        target = payload.get("$ref") if isinstance(payload, Mapping) else None
        if not isinstance(target, str) or not target.startswith(_SCHEMA_REF):
            errors.append(f"{where}: 'payload' must reference '{_SCHEMA_REF}<name>'")
            continue
        if target[len(_SCHEMA_REF):] not in schemas:
            errors.append(f"{where}: payload references the unknown schema '{target}'")
    return errors


def _reference_errors(
    references: Any, where: str, member: str, prefix: str, known: Mapping[str, Any]
) -> list[str]:
    if not isinstance(references, Mapping) or not references:
        return [f"{where}: '{member}' must be a non-empty mapping"]
    errors = []
    for name, reference in references.items():
        target = reference.get("$ref") if isinstance(reference, Mapping) else None
        if not isinstance(target, str) or not target.startswith(prefix):
            errors.append(f"{where}: {member}.{name} must reference '{prefix}<name>'")
            continue
        if target[len(prefix):] not in known:
            errors.append(f"{where}: {member}.{name} references the unknown entry '{target}'")
    return errors


def _parameter_errors(
    channel: Mapping[str, Any], address: str, where: str, known: Mapping[str, Any]
) -> list[str]:
    declared = channel.get("parameters", {})
    if not isinstance(declared, Mapping):
        return [f"{where}: 'parameters' must be a mapping"]
    placeholders = set(_PLACEHOLDER.findall(address))
    errors = []
    for name in sorted(placeholders - set(declared)):
        errors.append(f"{where}: the placeholder '{{{name}}}' is not declared in 'parameters'")
    for name in sorted(set(declared) - placeholders):
        errors.append(f"{where}: parameter '{name}' is not used by the address")
    for name, reference in declared.items():
        target = reference.get("$ref") if isinstance(reference, Mapping) else None
        if not isinstance(target, str) or not target.startswith(_PARAMETER_REF):
            errors.append(f"{where}: parameters.{name} must reference '{_PARAMETER_REF}<name>'")
            continue
        if target[len(_PARAMETER_REF):] not in known:
            errors.append(f"{where}: parameters.{name} references the unknown entry '{target}'")
    return errors


def _build_contract(document: Mapping[str, Any], source: Path) -> MqttContract:
    info = document["info"]
    topics = tuple(
        Topic(
            key=str(key),
            address=channel["address"],
            description=channel.get("description", ""),
            qos=int(channel["x-hq-qos"]),
            retained=bool(channel["x-hq-retained"]),
            messages=tuple(channel["messages"]),
            deprecated=bool(channel.get("deprecated", False)),
        )
        for key, channel in document["channels"].items()
    )
    return MqttContract(
        spec_version=document["asyncapi"],
        version=info["version"],
        title=info["title"],
        topics=topics,
        source=source,
    )
