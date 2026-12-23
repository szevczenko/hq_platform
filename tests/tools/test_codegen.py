"""Unit tests for the contract code generator (``tools/codegen``).

The suite covers the two halves of the generator:

* validation - a valid device contract and the MQTT contract of the repository
  are accepted, and every documented rule (schema shape, unique identifiers,
  typed default values, ranges, the file-name convention, the topic structure)
  rejects a document that breaks it;
* generation - the headers written to the output directory contain the
  identifiers of the contract, and the generated header compiles in the example
  that consumes it.

Every test writes into ``tmp_path``; nothing is generated into the repository.
"""

from __future__ import annotations

import copy
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
import yaml

import asyncapi
import cheader
import contract
import entity_type
import generate
import validate

REPO_ROOT = Path(__file__).resolve().parents[2]
CONTRACTS_DIR = REPO_ROOT / "contracts"
DEVICES_DIR = CONTRACTS_DIR / "devices"
ENTITIES_DIR = CONTRACTS_DIR / "entities"
MQTT_CONTRACT = CONTRACTS_DIR / "mqtt.asyncapi.yaml"
GENERATOR = REPO_ROOT / "tools" / "codegen" / "generate.py"
VALIDATOR = REPO_ROOT / "tools" / "codegen" / "validate.py"
DEMO_SOURCE = REPO_ROOT / "examples" / "common" / "contract_demo.c"
APP_SERVICES_INCLUDE = REPO_ROOT / "src" / "core" / "hq_app_services" / "include"
OSAL_INCLUDE = REPO_ROOT / "src" / "core" / "hq_osal" / "include"


# --------------------------------------------------------------------------
# Fixtures
# --------------------------------------------------------------------------


def base_device() -> dict:
    """A minimal valid device contract document."""

    return {
        "schema_version": 1,
        "device": {
            "id": "demo_device",
            "name": "Demo device",
            "description": "Device used by the generator tests.",
            "profile": "posix",
        },
        "entities": [
            {
                "id": "light",
                "name": "Light",
                "kind": "actuator",
                "state": [
                    {"id": "power", "type": "bool"},
                    {"id": "mode", "type": "enum", "values": ["off", "on"]},
                ],
                "events": ["state_changed"],
            }
        ],
        "commands": [
            {
                "id": "set_power",
                "description": "Switch the light.",
                "params": [{"id": "power", "type": "bool", "required": True}],
            }
        ],
        "parameters": [
            {
                "id": "timeout_ms",
                "type": "uint",
                "default": 1000,
                "min": 10,
                "max": 5000,
                "unit": "ms",
            }
        ],
    }


def write_device(directory: Path, document: dict, name: str = "demo_device") -> Path:
    """Write ``document`` as ``<name>.yaml`` and return the path."""

    path = directory / f"{name}.yaml"
    path.write_text(yaml.safe_dump(document, sort_keys=False), encoding="utf-8")
    return path


def invalid(document: dict, directory: Path, name: str = "demo_device") -> str:
    """Validate ``document`` and return the error message it produces."""

    path = write_device(directory, document, name)
    with pytest.raises(contract.ContractError) as error:
        contract.load_device(path)
    return str(error.value)


# --------------------------------------------------------------------------
# The contracts of the repository
# --------------------------------------------------------------------------


def test_repository_contracts_are_valid():
    """The shipped contracts validate and describe the documented topic set."""

    mqtt = asyncapi.load_mqtt_contract(MQTT_CONTRACT)
    addresses = [topic.address for topic in mqtt.topics]

    assert mqtt.spec_version.startswith("3.")
    assert len(mqtt.topics) == 15
    for required in asyncapi.REQUIRED_ADDRESSES:
        assert required in addresses

    devices = sorted(DEVICES_DIR.glob("*.yaml"))
    assert devices, "the repository ships at least one device contract"
    for path in devices:
        device = contract.load_device(path)
        assert device.id == path.stem
        assert device.entities


def test_validate_cli_accepts_the_repository_contracts(capsys):
    """``validate.py`` is the CI gate and must accept the shipped contracts."""

    assert validate.main([]) == 0
    assert "ok:" in capsys.readouterr().out


def test_validate_cli_rejects_a_broken_contract_tree(tmp_path, capsys):
    """A contract tree with one broken descriptor fails the gate."""

    contracts_dir = tmp_path / "contracts"
    (contracts_dir / "devices").mkdir(parents=True)
    shutil.copy(MQTT_CONTRACT, contracts_dir / "mqtt.asyncapi.yaml")
    document = base_device()
    document["entities"] = []
    write_device(contracts_dir / "devices", document)

    assert validate.main(["--contracts", str(contracts_dir)]) == 1
    assert "error:" in capsys.readouterr().err


# --------------------------------------------------------------------------
# Generation
# --------------------------------------------------------------------------


def test_generate_writes_headers_with_the_contract_identifiers(tmp_path):
    """The generated device header carries the identifiers of the contract."""

    device_path = write_device(tmp_path, base_device())
    out_dir = tmp_path / "gen"

    assert generate.main([str(device_path), "--out", str(out_dir)]) == 0

    topics_header = out_dir / cheader.topics_header_name()
    device_header = out_dir / cheader.device_header_name(contract.load_device(device_path))
    assert topics_header.is_file()
    assert device_header.is_file()

    text = device_header.read_text(encoding="utf-8")
    assert "#ifndef HQ_CONTRACT_DEMO_DEVICE_H" in text
    assert '#define HQ_CONTRACT_DEMO_DEVICE_ID "demo_device"' in text
    assert "HQ_CONTRACT_DEMO_DEVICE_ENTITY_LIGHT = 0" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_STATE_LIGHT_POWER = 0" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_SET_POWER = 0" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_PARAM_TIMEOUT_MS_DEFAULT 1000u" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_PARAM_TIMEOUT_MS_MIN 10u" in text
    assert '#define HQ_CONTRACT_DEMO_DEVICE_PARAM_TIMEOUT_MS_UNIT "ms"' in text
    assert '#include "hq_mqtt_topics.h"' in text

    topics_text = topics_header.read_text(encoding="utf-8")
    assert "#ifndef HQ_MQTT_TOPICS_H" in topics_text
    assert (
        '#define HQ_MQTT_TOPIC_DEVICE_STATE "hq/v1/{site_id}/{device_id}/state"'
        in topics_text
    )
    assert "HQ_MQTT_TOPIC_COUNT 15u" in topics_text


def test_generate_cli_is_the_documented_command(tmp_path):
    """``python tools/codegen/generate.py <contract> --out <dir>`` works standalone."""

    out_dir = tmp_path / "gen"
    result = subprocess.run(
        [
            sys.executable,
            str(GENERATOR),
            str(DEVICES_DIR / "puzzle_rfid.yaml"),
            "--out",
            str(out_dir),
        ],
        capture_output=True,
        text=True,
        check=False,
    )

    assert result.returncode == 0, result.stderr
    assert (out_dir / "hq_contract_puzzle_rfid.h").is_file()
    assert (out_dir / "hq_mqtt_topics.h").is_file()
    assert "hq_contract_puzzle_rfid.h" in result.stdout


def test_generate_cli_rejects_an_invalid_contract(tmp_path):
    """An invalid contract produces no header and a non-zero exit status."""

    document = base_device()
    document["commands"] = "not a list"
    device_path = write_device(tmp_path, document)
    out_dir = tmp_path / "gen"

    result = subprocess.run(
        [sys.executable, str(GENERATOR), str(device_path), "--out", str(out_dir)],
        capture_output=True,
        text=True,
        check=False,
    )

    assert result.returncode == 1
    assert result.stderr.startswith("error:")
    assert not out_dir.exists()


def test_generate_reports_every_finding_of_a_document(tmp_path):
    """Validation reports all problems of a document, not only the first one."""

    document = base_device()
    document["entities"][0]["state"].append({"id": "power", "type": "bool"})
    document["parameters"][0]["default"] = 999999
    message = invalid(document, tmp_path)

    assert "duplicate state field identifier 'power'" in message
    assert "above max" in message


# --------------------------------------------------------------------------
# The generated header compiles
# --------------------------------------------------------------------------


def _compiler() -> str:
    for candidate in ("cc", "gcc", "clang"):
        found = shutil.which(candidate)
        if found:
            return found
    pytest.skip("no C compiler available")


def _compile(source: Path, include_dirs: list[Path], output: Path) -> None:
    command = [
        _compiler(),
        "-std=c99",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wpedantic",
    ]
    for directory in include_dirs:
        command.extend(["-I", str(directory)])
    command.extend([str(source), "-o", str(output)])
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr


def test_generated_header_compiles_in_the_example(tmp_path):
    """The example of the repository compiles and runs against the header."""

    out_dir = tmp_path / "gen"
    assert generate.main([str(DEVICES_DIR / "puzzle_rfid.yaml"), "--out", str(out_dir)]) == 0

    binary = tmp_path / "contract_demo"
    _compile(DEMO_SOURCE, [out_dir, APP_SERVICES_INCLUDE, OSAL_INCLUDE], binary)

    result = subprocess.run([str(binary)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr
    assert "contract puzzle_rfid 'RFID puzzle node'" in result.stdout
    assert "hq/v1/{site_id}/{device_id}/state" in result.stdout
    assert "timeout_ms default=60000" in result.stdout


def test_generated_header_compiles_with_empty_metadata_tables(tmp_path):
    """A contract without state, events, commands or parameters still compiles."""

    document = base_device()
    document["entities"] = [{"id": "thing", "name": "Thing", "kind": "sensor"}]
    document["commands"] = []
    document["parameters"] = []
    device_path = write_device(tmp_path, document)
    out_dir = tmp_path / "gen"
    assert generate.main([str(device_path), "--out", str(out_dir)]) == 0

    source = tmp_path / "bare.c"
    source.write_text(
        '#include "hq_contract_demo_device.h"\n'
        "\n"
        "int main(void)\n"
        "{\n"
        "\tconst hq_contract_demo_device_meta_t *meta = hq_contract_demo_device_meta();\n"
        "\n"
        "\treturn (meta->command_count == 0u && meta->state_count == 0u &&\n"
        "\t\tmeta->state == NULL) ? 0 : 1;\n"
        "}\n",
        encoding="utf-8",
    )
    binary = tmp_path / "bare"
    _compile(source, [out_dir], binary)
    assert subprocess.run([str(binary)], check=False).returncode == 0


def test_two_generated_headers_can_share_one_translation_unit(tmp_path):
    """Every generated symbol is prefixed, so two contracts can be combined."""

    out_dir = tmp_path / "gen"
    contracts = sorted(DEVICES_DIR.glob("*.yaml"))
    assert generate.main([str(path) for path in contracts] + ["--out", str(out_dir)]) == 0

    source = tmp_path / "both.c"
    source.write_text(
        '#include "hq_contract_puzzle_rfid.h"\n'
        '#include "hq_contract_rgb_lamp.h"\n'
        "\n"
        "int main(void)\n"
        "{\n"
        "\tconst hq_contract_puzzle_rfid_meta_t *puzzle = hq_contract_puzzle_rfid_meta();\n"
        "\tconst hq_contract_rgb_lamp_meta_t *lamp = hq_contract_rgb_lamp_meta();\n"
        "\n"
        "\treturn (puzzle->entity_count > 0u && lamp->entity_count > 0u) ? 0 : 1;\n"
        "}\n",
        encoding="utf-8",
    )
    binary = tmp_path / "both"
    _compile(source, [out_dir], binary)
    assert subprocess.run([str(binary)], check=False).returncode == 0


# --------------------------------------------------------------------------
# Device contract validation
# --------------------------------------------------------------------------


def _duplicate_enum_value(document: dict) -> None:
    """Turn the first parameter into an enum with a repeated value."""

    parameter = document["parameters"][0]
    parameter.pop("min", None)
    parameter.pop("max", None)
    parameter.update({"type": "enum", "values": ["a", "a"], "default": "a"})


@pytest.mark.parametrize(
    "mutate, expected",
    [
        pytest.param(
            lambda document: document.pop("commands"), "'commands' is a required property",
            id="missing-commands",
        ),
        pytest.param(
            lambda document: document.update({"canopen": {}}),
            "Additional properties are not allowed",
            id="unknown-section",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"id": "Light"}),
            "does not match",
            id="identifier-pattern",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"kind": "gadget"}),
            "is not one of",
            id="unknown-kind",
        ),
        pytest.param(
            lambda document: document["entities"][0]["state"].append(
                {"id": "mode", "type": "enum", "values": ["off", "on"]}
            ),
            "duplicate state field identifier 'mode'",
            id="duplicate-state-field",
        ),
        pytest.param(
            lambda document: document["entities"].append(copy.deepcopy(document["entities"][0])),
            "duplicate entity identifier 'light'",
            id="duplicate-entity",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"default": "1000"}),
            "is not an unsigned integer",
            id="default-type",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"default": 1}),
            "below min",
            id="default-below-min",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"min": 5000, "max": 10}),
            "is greater than",
            id="min-above-max",
        ),
        pytest.param(
            lambda document: document["entities"][0]["state"][0].update({"required": True}),
            "'required' is only meaningful on command parameters",
            id="required-on-state",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"type": "enum"}),
            "'values' is a required property",
            id="enum-without-values",
        ),
        pytest.param(
            _duplicate_enum_value,
            "duplicate enum value",
            id="duplicate-enum-value",
        ),
    ],
)
def test_invalid_device_documents_are_rejected(tmp_path, mutate, expected):
    """Every documented rule of the device contract format is enforced."""

    document = base_device()
    mutate(document)
    assert expected in invalid(document, tmp_path)


def test_device_identifier_must_match_the_file_name(tmp_path):
    """The identifier is the prefix of the generated symbols and the file name."""

    document = base_device()
    message = invalid(document, tmp_path, name="other_name")
    assert "must match the file name" in message


def test_invalid_yaml_syntax_is_reported(tmp_path):
    """A document that is not YAML at all is a contract error, not a traceback."""

    path = tmp_path / "demo_device.yaml"
    path.write_text("schema_version: 1\ndevice: [unclosed\n", encoding="utf-8")

    with pytest.raises(contract.ContractError) as error:
        contract.load_device(path)
    assert "invalid YAML" in str(error.value)


def test_empty_document_is_reported(tmp_path):
    """An empty file is rejected with an explicit message."""

    path = tmp_path / "demo_device.yaml"
    path.write_text("", encoding="utf-8")

    with pytest.raises(contract.ContractError) as error:
        contract.load_device(path)
    assert "the document is empty" in str(error.value)


def test_missing_file_is_reported(tmp_path):
    """A missing contract is a contract error as well."""

    with pytest.raises(contract.ContractError) as error:
        contract.load_device(tmp_path / "absent.yaml")
    assert "cannot read file" in str(error.value)


# --------------------------------------------------------------------------
# Entity type contracts
# --------------------------------------------------------------------------


def base_entity_type() -> dict:
    """A minimal valid entity type contract document."""

    return {
        "schema_version": 1,
        "type": {
            "id": "demo_type",
            "name": "Demo type",
            "description": "Entity type used by the generator tests.",
        },
        "state": [
            {"id": "power", "type": "bool"},
            {"id": "mode", "type": "enum", "values": ["off", "on"]},
        ],
        "events": ["state_changed"],
        "commands": [
            {
                "id": "set_power",
                "description": "Switch the entity.",
                "params": [{"id": "power", "type": "bool", "required": True}],
            }
        ],
        "parameters": [
            {
                "id": "timeout_ms",
                "type": "uint",
                "default": 1000,
                "min": 10,
                "max": 5000,
                "unit": "ms",
            }
        ],
    }


def write_entity_type(
    directory: Path, document: dict, name: str = "demo_type"
) -> Path:
    """Write ``document`` as ``<name>.yaml`` and return the path."""

    path = directory / f"{name}.yaml"
    path.write_text(yaml.safe_dump(document, sort_keys=False), encoding="utf-8")
    return path


def invalid_entity_type(
    document: dict, directory: Path, name: str = "demo_type"
) -> str:
    """Validate ``document`` and return the error message it produces."""

    path = write_entity_type(directory, document, name)
    with pytest.raises(entity_type.ContractError) as error:
        entity_type.load_entity_type(path)
    return str(error.value)


def test_repository_entity_types_are_valid():
    """The four shipped entity types validate and match ESCAPE_ROOM_POC §4.1."""

    paths = sorted(ENTITIES_DIR.glob("*.yaml"))
    assert {path.stem for path in paths} == {
        "input",
        "output",
        "rfid_reader",
        "puzzle",
    }

    types = {path.stem: entity_type.load_entity_type(path) for path in paths}
    for name, declared in types.items():
        assert declared.id == name
        assert declared.schema_version == 1

    assert [field.id for field in types["input"].state] == ["active"]
    assert types["input"].events == (
        entity_type.Event(id="activated"),
        entity_type.Event(id="deactivated"),
    )
    assert types["input"].commands == ()
    assert {param.id for param in types["input"].parameters} == {
        "invert",
        "debounce_ms",
    }

    assert [field.id for field in types["output"].state] == ["on", "level"]
    assert types["output"].events == ()
    assert {command.id for command in types["output"].commands} == {"set", "pulse"}
    assert {param.id for param in types["output"].parameters} == {
        "invert",
        "failsafe",
    }

    assert [field.id for field in types["rfid_reader"].state] == ["present", "uid"]
    tag_detected, tag_removed = types["rfid_reader"].events
    assert tag_detected.id == "tag_detected"
    assert [field.id for field in tag_detected.data] == ["uid"]
    assert tag_detected.data[0].type == "string"
    assert tag_removed == entity_type.Event(id="tag_removed")
    assert types["rfid_reader"].commands == ()
    assert types["rfid_reader"].parameters == ()

    assert [field.id for field in types["puzzle"].state] == [
        "state",
        "attempts",
        "solved",
        "solve_reason",
    ]
    assert [event.id for event in types["puzzle"].events] == [
        "state_changed",
        "solved",
        "attempt",
        "fault",
    ]
    assert all(event.data == () for event in types["puzzle"].events)
    assert {command.id for command in types["puzzle"].commands} == {
        "start",
        "stop",
        "reset",
        "solve",
        "write",
        "unlock",
    }


def test_validate_cli_rejects_a_broken_entity_type(tmp_path, capsys):
    """One broken entity type fails the contracts gate."""

    contracts_dir = tmp_path / "contracts"
    shutil.copytree(DEVICES_DIR, contracts_dir / "devices")
    shutil.copytree(ENTITIES_DIR, contracts_dir / "entities")
    shutil.copy(MQTT_CONTRACT, contracts_dir / "mqtt.asyncapi.yaml")

    document = base_entity_type()
    document["type"]["id"] = "input"
    document["events"].append("state_changed")
    write_entity_type(contracts_dir / "entities", document, name="input")

    assert validate.main(["--contracts", str(contracts_dir)]) == 1
    assert "duplicate event identifier 'state_changed'" in capsys.readouterr().err


@pytest.mark.parametrize(
    "mutate, expected",
    [
        pytest.param(
            lambda document: document.pop("commands"),
            "'commands' is a required property",
            id="missing-commands",
        ),
        pytest.param(
            lambda document: document.pop("parameters"),
            "'parameters' is a required property",
            id="missing-parameters",
        ),
        pytest.param(
            lambda document: document.pop("type"),
            "'type' is a required property",
            id="missing-type",
        ),
        pytest.param(
            lambda document: document.update({"canopen": {}}),
            "Additional properties are not allowed",
            id="unknown-section",
        ),
        pytest.param(
            lambda document: document["type"].update({"id": "Demo"}),
            "does not match",
            id="identifier-pattern",
        ),
        pytest.param(
            lambda document: document["type"].update({"name": ""}),
            "should be non-empty",
            id="empty-name",
        ),
        pytest.param(
            lambda document: document["state"][0].update({"type": "date"}),
            "is not one of",
            id="unknown-value-type",
        ),
        pytest.param(
            lambda document: document["events"].append(42),
            "is not of type 'string', 'object'",
            id="event-not-a-string-or-object",
        ),
        pytest.param(
            lambda document: document["events"].append({"description": "no id"}),
            "'id' is a required property",
            id="event-object-without-id",
        ),
        pytest.param(
            lambda document: document["events"].append({"id": "state_changed", "uid": 1}),
            "Additional properties are not allowed",
            id="event-unknown-member",
        ),
        pytest.param(
            lambda document: document["events"].append(
                {"id": "tag", "data": [{"id": "uid", "type": "date"}]}
            ),
            "is not one of",
            id="event-data-unknown-type",
        ),
        pytest.param(
            lambda document: document["events"].append(
                {
                    "id": "tag",
                    "data": [{"id": "uid", "type": "string"}, {"id": "uid", "type": "string"}],
                }
            ),
            "duplicate data field identifier 'uid'",
            id="event-duplicate-data-field",
        ),
        pytest.param(
            lambda document: document["events"].append(
                {"id": "tag", "data": [{"id": "uid", "type": "string", "required": True}]}
            ),
            "'required' is only meaningful on command parameters",
            id="event-data-required",
        ),
        pytest.param(
            lambda document: document["events"].append(
                {"id": "tag", "data": [{"id": "level", "type": "uint", "min": 5, "max": 1}]}
            ),
            "is greater than",
            id="event-data-min-above-max",
        ),
        pytest.param(
            lambda document: document["state"].append(
                {"id": "mode", "type": "enum", "values": ["off", "on"]}
            ),
            "duplicate state field identifier 'mode'",
            id="duplicate-state-field",
        ),
        pytest.param(
            lambda document: document["events"].append("state_changed"),
            "duplicate event identifier 'state_changed'",
            id="duplicate-event",
        ),
        pytest.param(
            lambda document: document["commands"].append(
                copy.deepcopy(document["commands"][0])
            ),
            "duplicate command identifier 'set_power'",
            id="duplicate-command",
        ),
        pytest.param(
            lambda document: document["commands"][0]["params"].append(
                {"id": "power", "type": "bool"}
            ),
            "duplicate parameter identifier 'power'",
            id="duplicate-command-parameter",
        ),
        pytest.param(
            lambda document: document["parameters"].append(
                copy.deepcopy(document["parameters"][0])
            ),
            "duplicate parameter identifier 'timeout_ms'",
            id="duplicate-parameter",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"default": "1000"}),
            "is not an unsigned integer",
            id="default-type",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"default": 1}),
            "below min",
            id="default-below-min",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"default": 9000}),
            "above max",
            id="default-above-max",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"min": 5000, "max": 10}),
            "is greater than",
            id="min-above-max",
        ),
        pytest.param(
            lambda document: document["state"][0].update({"required": True}),
            "'required' is only meaningful on command parameters",
            id="required-on-state",
        ),
        pytest.param(
            lambda document: document["parameters"][0].update({"type": "enum"}),
            "'values' is a required property",
            id="enum-without-values",
        ),
        pytest.param(
            lambda document: document["state"][0].update({"min": 0}),
            "should not be valid",
            id="range-on-bool",
        ),
    ],
)
def test_invalid_entity_type_documents_are_rejected(tmp_path, mutate, expected):
    """Every documented rule of the entity type format is enforced."""

    document = base_entity_type()
    mutate(document)
    assert expected in invalid_entity_type(document, tmp_path)


def _duplicate_enum_value_in_entity_type(document: dict) -> None:
    """Turn the first parameter into an enum with a repeated value."""

    parameter = document["parameters"][0]
    parameter.pop("min", None)
    parameter.pop("max", None)
    parameter.update({"type": "enum", "values": ["a", "a"], "default": "a"})


def test_entity_type_event_objects_and_bare_strings(tmp_path):
    """An event may carry a description and typed data fields; a string is shorthand."""

    document = base_entity_type()
    document["events"] = [
        "state_changed",
        {
            "id": "tag_detected",
            "description": "A tag was presented.",
            "data": [{"id": "uid", "type": "string"}],
        },
    ]
    path = write_entity_type(tmp_path, document)
    parsed = entity_type.load_entity_type(path)

    assert parsed.events == (
        entity_type.Event(id="state_changed"),
        entity_type.Event(
            id="tag_detected",
            description="A tag was presented.",
            data=(contract.ValueField(id="uid", type="string"),),
        ),
    )


def test_entity_type_event_ids_are_unique_across_forms(tmp_path):
    """A string and an object event may not declare the same identifier."""

    document = base_entity_type()
    document["events"].append({"id": "state_changed"})
    message = invalid_entity_type(document, tmp_path)
    assert "duplicate event identifier 'state_changed'" in message


def test_entity_type_duplicate_enum_value_is_rejected(tmp_path):
    """Enum values are unique."""

    document = base_entity_type()
    _duplicate_enum_value_in_entity_type(document)
    assert "duplicate enum value" in invalid_entity_type(document, tmp_path)


def test_entity_type_identifier_must_match_the_file_name(tmp_path):
    """The type identifier is the entity type name and the file name."""

    document = base_entity_type()
    message = invalid_entity_type(document, tmp_path, name="other_type")
    assert "must match the file name" in message


def test_invalid_entity_type_yaml_is_reported(tmp_path):
    """A document that is not YAML is a contract error, not a traceback."""

    path = tmp_path / "demo_type.yaml"
    path.write_text("schema_version: 1\ntype: [unclosed\n", encoding="utf-8")

    with pytest.raises(entity_type.ContractError) as error:
        entity_type.load_entity_type(path)
    assert "invalid YAML" in str(error.value)


def test_empty_entity_type_document_is_reported(tmp_path):
    """An empty file is rejected with an explicit message."""

    path = tmp_path / "demo_type.yaml"
    path.write_text("", encoding="utf-8")

    with pytest.raises(entity_type.ContractError) as error:
        entity_type.load_entity_type(path)
    assert "the document is empty" in str(error.value)


def test_missing_entity_type_file_is_reported(tmp_path):
    """A missing entity type contract is a contract error as well."""

    with pytest.raises(entity_type.ContractError) as error:
        entity_type.load_entity_type(tmp_path / "absent.yaml")
    assert "cannot read file" in str(error.value)


# --------------------------------------------------------------------------
# MQTT contract validation
# --------------------------------------------------------------------------


def mqtt_document() -> dict:
    """The MQTT contract of the repository as a mutable document."""

    return yaml.safe_load(MQTT_CONTRACT.read_text(encoding="utf-8"))


def mqtt_errors(document: dict) -> str:
    errors = asyncapi.validate_mqtt_document(document, MQTT_CONTRACT)
    assert errors, "the document is expected to be invalid"
    return "\n".join(errors)


def test_mqtt_contract_topics_carry_qos_and_retention():
    """QoS and retention come from the contract, not from the C code."""

    mqtt = asyncapi.load_mqtt_contract(MQTT_CONTRACT)
    topics = {topic.key: topic for topic in mqtt.topics}

    assert topics["device_availability"].retained is True
    assert topics["device_availability"].qos == 1
    assert topics["device_event"].retained is False
    assert topics["device_health"].qos == 0
    assert topics["puzzle_command"].placeholders == (
        "site_id",
        "room_id",
        "device_id",
        "puzzle_id",
        "name",
    )


@pytest.mark.parametrize(
    "mutate, expected",
    [
        pytest.param(
            lambda document: document.update({"asyncapi": "2.6.0"}),
            "'asyncapi' must be an AsyncAPI 3 version string",
            id="spec-version",
        ),
        pytest.param(
            lambda document: document["channels"]["device_state"].pop("x-hq-qos"),
            "x-hq-qos must be 0, 1 or 2",
            id="missing-qos",
        ),
        pytest.param(
            lambda document: document["channels"]["device_state"].pop("x-hq-retained"),
            "x-hq-retained must be a boolean",
            id="missing-retention",
        ),
        pytest.param(
            lambda document: document["channels"]["device_state"].update(
                {"address": "other/v1/{site_id}/{device_id}/state"}
            ),
            "must start with 'hq/v1/'",
            id="wrong-namespace",
        ),
        pytest.param(
            lambda document: document["channels"]["device_state"]["parameters"].pop("device_id"),
            "the placeholder '{device_id}' is not declared",
            id="undeclared-placeholder",
        ),
        pytest.param(
            lambda document: document["channels"]["device_state"]["messages"].update(
                {"state": {"$ref": "#/components/messages/absent"}}
            ),
            "references the unknown entry",
            id="unknown-message",
        ),
        pytest.param(
            lambda document: document["operations"]["publish_device_state"]["channel"].update(
                {"$ref": "#/channels/absent"}
            ),
            "references the unknown channel 'absent'",
            id="unknown-channel",
        ),
        pytest.param(
            lambda document: document["operations"].pop("publish_device_state"),
            "channel 'device_state' is not used by any operation",
            id="unused-channel",
        ),
        pytest.param(
            lambda document: document["channels"].pop("game_heartbeat"),
            "the required topic 'hq/v1/{site_id}/{room_id}/gm/heartbeat' is missing",
            id="missing-core-topic",
        ),
    ],
)
def test_invalid_mqtt_documents_are_rejected(mutate, expected):
    """The structure the generator relies on is enforced."""

    document = mqtt_document()
    mutate(document)
    assert expected in mqtt_errors(document)


def test_mqtt_contract_must_be_a_mapping():
    """A document that is not a mapping is rejected with one clear message."""

    errors = asyncapi.validate_mqtt_document(["not", "a", "mapping"], MQTT_CONTRACT)
    assert errors == [f"{MQTT_CONTRACT}: the document must be a mapping"]


def test_generate_rejects_a_broken_mqtt_contract(tmp_path):
    """A broken topic contract stops the generation before anything is written."""

    mqtt_path = tmp_path / "mqtt.asyncapi.yaml"
    document = mqtt_document()
    document["channels"]["device_state"]["x-hq-qos"] = 7
    mqtt_path.write_text(yaml.safe_dump(document, sort_keys=False), encoding="utf-8")

    device_path = write_device(tmp_path, base_device())
    out_dir = tmp_path / "gen"
    result = generate.main(
        [str(device_path), "--out", str(out_dir), "--asyncapi", str(mqtt_path)]
    )

    assert result == 1
    assert not out_dir.exists()


# --------------------------------------------------------------------------
# Entity table for the integration (ARCH-21)
# --------------------------------------------------------------------------


def test_integration_table_of_the_rgb_lamp():
    device = contract.load_device(DEVICES_DIR / "rgb_lamp.yaml")
    rows = cheader.integration_entities(device)
    assert rows == [
        {
            "id": "light",
            "name": "Light",
            "kind": "LIGHT",
            "state_path": "light.power",
            "command": "set_power",
            "level_path": "light.brightness",
            "level_command": "set_brightness",
            "level_max": "100",
        }
    ]


def test_integration_table_makes_sensors_from_plain_state_fields():
    device = contract.load_device(DEVICES_DIR / "puzzle_rfid.yaml")
    rows = cheader.integration_entities(device)
    assert rows and all(row["kind"] == "SENSOR" for row in rows)
    assert all(row["state_path"].count(".") == 1 for row in rows)


def test_integration_table_compiles_and_is_opt_in(tmp_path):
    out_dir = tmp_path / "gen"
    assert generate.main([str(DEVICES_DIR / "rgb_lamp.yaml"), "--out", str(out_dir)]) == 0
    include = REPO_ROOT / "src" / "integrations" / "hq_integration" / "include"
    source = tmp_path / "use.c"
    source.write_text(
        "#define HQ_CONTRACT_INTEGRATION_ENTITIES\n"
        '#include "hq_contract_rgb_lamp.h"\n'
        "int main(void) { return (int)HQ_CONTRACT_RGB_LAMP_INTEGRATION_ENTITY_COUNT - 1 +\n"
        "  (hq_contract_rgb_lamp_integration_entities[0].level_max != 100); }\n",
        encoding="utf-8",
    )
    binary = tmp_path / "use"
    _compile(source, [out_dir, include], binary)
    assert subprocess.run([str(binary)], check=False).returncode == 0


@pytest.mark.parametrize(
    "mutation, message",
    [
        (lambda i: i.update(power="mode"), "must be a bool state field"),
        (lambda i: i.update(power_command="nope"), "is not a command"),
        (lambda i: i.update(level="power", level_command="set_power"), "uint state field"),
        (lambda i: i.pop("level_command"), "go together"),
    ],
)
def test_integration_block_is_checked(tmp_path, mutation, message):
    document = base_device()
    document["entities"][0]["state"].append({"id": "level", "type": "uint", "min": 0, "max": 10})
    document["entities"][0]["integration"] = {
        "component": "light",
        "power": "power",
        "power_command": "set_power",
        "level": "level",
        "level_command": "set_power",
    }
    mutation(document["entities"][0]["integration"])
    assert message in invalid(document, tmp_path)


def test_unbuildable_integration_table_breaks_only_opt_in_consumers(tmp_path):
    document = base_device()
    document["entities"] = [
        {"id": "environment_sensor", "name": "Env", "kind": "sensor",
         "state": [{"id": "humidity_percent", "type": "uint"}]}
    ]
    out_dir = tmp_path / "gen"
    assert generate.main([str(write_device(tmp_path, document)), "--out", str(out_dir)]) == 0
    header = (out_dir / "hq_contract_demo_device.h").read_text(encoding="utf-8")
    assert '#error "integration entity table:' in header
    include = REPO_ROOT / "src" / "integrations" / "hq_integration" / "include"
    plain = tmp_path / "plain.c"
    plain.write_text('#include "hq_contract_demo_device.h"\nint main(void){return 0;}\n', encoding="utf-8")
    _compile(plain, [out_dir, include], tmp_path / "plain")  # does not opt in: fine


def test_integration_table_rejects_clashes():
    base = contract.parse_device(base_device(), "demo_device.yaml")
    doc = base_device()
    doc["entities"] = [
        {"id": "door", "name": "D", "kind": "sensor", "state": [{"id": "lock_state", "type": "uint"}]},
        {"id": "door_lock", "name": "L", "kind": "sensor", "state": [{"id": "state", "type": "uint"}]},
    ]
    device = contract.parse_device(doc, "demo_device.yaml")
    with pytest.raises(contract.ContractError, match="occurs twice"):
        cheader.integration_entities(device)
    doc["entities"] = [
        {"id": "c", "name": "C", "kind": "sensor", "state": [{"id": "values", "type": "uint"}]}
    ]
    with pytest.raises(contract.ContractError, match="dict method"):
        cheader.integration_entities(contract.parse_device(doc, "demo_device.yaml"))
    assert base is not None
