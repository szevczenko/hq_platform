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

import ast
import copy
import dataclasses
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace

import jsonschema
import pytest
import yaml

import asyncapi
import canopen_map
import canopen_od
import catalog
import cheader
import contract
import entity_type
import generate
import gateway_table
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
ENTITY_INCLUDE = REPO_ROOT / "src" / "domain" / "hq_entity" / "include"


# --------------------------------------------------------------------------
# Fixtures
# --------------------------------------------------------------------------


def base_device() -> dict:
    """A minimal valid version 2 device contract document."""

    return {
        "schema_version": 2,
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
                "type": "demo_type",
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


def write_entities(directory: Path, *documents: dict) -> Path:
    """Write entity type documents into ``<directory>/entities`` and return the dir."""

    entity_dir = directory / "entities"
    entity_dir.mkdir(parents=True, exist_ok=True)
    for document in documents or (base_entity_type(),):
        type_id = document["type"]["id"]
        (entity_dir / f"{type_id}.yaml").write_text(
            yaml.safe_dump(document, sort_keys=False), encoding="utf-8"
        )
    return entity_dir


def invalid(
    document: dict,
    directory: Path,
    name: str = "demo_device",
    entity_types: list[dict] | None = None,
) -> str:
    """Validate ``document`` and return the error message it produces."""

    entity_dir = write_entities(directory, *(entity_types or [base_entity_type()]))
    path = write_device(directory, document, name)
    with pytest.raises(contract.ContractError) as error:
        contract.load_device(path, entities_dirs=[entity_dir])
    return str(error.value)


# --------------------------------------------------------------------------
# The contracts of the repository
# --------------------------------------------------------------------------


def test_repository_contracts_are_valid():
    """The shipped contracts validate and describe the documented topic set."""

    mqtt = asyncapi.load_mqtt_contract(MQTT_CONTRACT)
    addresses = [topic.address for topic in mqtt.topics]

    assert mqtt.spec_version.startswith("3.")
    assert len(mqtt.topics) == 12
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


# --------------------------------------------------------------------------
# Presentation profiles and the Node-RED catalogue
# --------------------------------------------------------------------------


def test_catalog_cli_writes_a_schema_valid_document(tmp_path):
    """``generate.py --catalog`` writes one JSON with types and profiles."""

    output = tmp_path / "catalog.json"
    assert generate.main(["--catalog", str(output)]) == 0

    document = json.loads(output.read_text(encoding="utf-8"))
    jsonschema.Draft202012Validator(catalog.load_catalog_schema()).validate(document)
    assert catalog.validate_catalog_document(document, output) == []

    assert document["catalog_version"] == catalog.CATALOG_VERSION
    assert {"input", "output", "rfid_reader", "puzzle"} <= set(document["entity_types"])
    assert set(document["profiles"]) == {"lock", "light", "contact"}


def test_repository_profiles_define_labels_aliases_and_failsafe():
    """The three shipped profiles carry the labels and aliases of the POC."""

    profiles = catalog.load_profiles(
        None, catalog.collect_entity_types()
    )

    assert profiles["lock"]["label"] == "Lock"
    assert profiles["lock"]["failsafe"] == "off"
    unlock = profiles["lock"]["commands"]["unlock"]
    assert unlock["command"] == "set"
    assert unlock["params"] == {"on": False}
    lock = profiles["lock"]["commands"]["lock"]
    assert lock["command"] == "set"
    assert lock["params"] == {"on": True}

    assert profiles["light"]["label"] == "Light"
    assert profiles["light"]["type"] == "output"
    assert profiles["light"]["failsafe"] == "off"
    assert profiles["light"]["commands"]["on"] == {
        "command": "set",
        "params": {"on": True},
    }
    assert profiles["light"]["commands"]["off"] == {
        "command": "set",
        "params": {"on": False},
    }
    assert profiles["light"]["commands"]["pulse"] == {
        "command": "pulse",
        "from_caller": ["ms"],
    }
    assert set(profiles["light"]["commands"]) == {"on", "off", "pulse"}

    assert profiles["contact"]["label"] == "Contact"
    assert profiles["contact"]["type"] == "input"
    assert profiles["contact"]["events"] == {
        "opened": "activated",
        "closed": "deactivated",
    }


def test_catalog_merges_every_entity_directory(tmp_path):
    """An extra entity directory contributes its types and its profiles."""

    extra = tmp_path / "extra"
    extra.mkdir()
    extra_type = base_entity_type()
    extra_type["type"]["id"] = "extra_type"
    write_entity_type(extra, extra_type, name="extra_type")
    (extra / catalog.PROFILES_FILENAME).write_text(
        yaml.safe_dump(
            {
                "schema_version": 1,
                "profiles": {
                    "extra_profile": {
                        "label": "Extra",
                        "type": "extra_type",
                        "commands": {
                            "switch": {
                                "command": "set_power",
                                "params": {"power": True},
                            }
                        },
                        "events": {"changed": "state_changed"},
                    }
                },
            },
            sort_keys=False,
        ),
        encoding="utf-8",
    )

    output = tmp_path / "catalog.json"
    assert (
        generate.main(
            ["--catalog", str(output), "--entities-dir", str(extra)]
        )
        == 0
    )
    document = json.loads(output.read_text(encoding="utf-8"))

    assert "extra_type" in document["entity_types"]
    assert "input" in document["entity_types"]
    assert document["profiles"]["extra_profile"]["type"] == "extra_type"
    assert "lock" in document["profiles"]
    jsonschema.Draft202012Validator(catalog.load_catalog_schema()).validate(document)


def test_invalid_profile_references_are_rejected(tmp_path):
    """A profile that names an unknown type, command or event fails validation."""

    profile_path = tmp_path / catalog.PROFILES_FILENAME
    document = {
        "schema_version": 1,
        "profiles": {
            "broken": {
                "label": "Broken",
                "type": "output",
                "commands": {
                    "nope": {"command": "missing"},
                },
                "events": {"ghost": "missing_event"},
            },
            "orphan": {
                "label": "Orphan",
                "type": "absent_type",
                "commands": {},
                "events": {},
            },
        },
    }
    profile_path.write_text(yaml.safe_dump(document, sort_keys=False), encoding="utf-8")

    with pytest.raises(contract.ContractError) as error:
        catalog.load_profiles(profile_path, catalog.collect_entity_types())

    message = str(error.value)
    assert "unknown command 'missing'" in message
    assert "unknown event 'missing_event'" in message
    assert "unknown entity type 'absent_type'" in message


def _alias_problems(tmp_path, alias):
    """Problems of one command alias on a type with a parameter of every type."""

    extra_type = base_entity_type()
    extra_type["type"]["id"] = "alias_type"
    extra_type["commands"] = [
        {
            "id": "apply",
            "description": "Apply.",
            "params": [
                {"id": "flag", "type": "bool"},
                {"id": "ms", "type": "uint", "min": 1, "max": 600, "required": True},
                {"id": "count", "type": "uint"},
                {"id": "offset", "type": "int"},
                {"id": "ratio", "type": "float", "min": 0, "max": 1},
                {"id": "label", "type": "string"},
                {"id": "mode", "type": "enum", "values": ["slow", "fast"]},
            ],
        }
    ]
    path = write_entity_type(tmp_path, extra_type, name="alias_type")
    declared = entity_type.load_entity_type(path)
    document = {
        "schema_version": 1,
        "profiles": {
            "checked": {
                "label": "Checked",
                "type": "alias_type",
                "commands": {"go": {"command": "apply", **alias}},
                "events": {},
            }
        },
    }
    return catalog.validate_profiles_document(
        document, catalog.PROFILES_FILENAME, {declared.id: declared}
    )


@pytest.mark.parametrize(
    "name, value, expected",
    [
        ("flag", 1, "is not a bool"),
        ("ms", "10", "is not an unsigned integer"),
        ("ms", True, "is not an unsigned integer"),
        ("ms", 1.5, "is not an unsigned integer"),
        ("offset", 0.5, "is not an integer"),
        ("ratio", "half", "is not a number"),
        ("label", 3, "is not a string"),
        ("mode", "medium", "is not one of"),
        ("mode", 1, "is not one of"),
        ("ms", 0, "is below min"),
        ("ms", 601, "is above max"),
        ("ratio", 1.5, "is above max"),
        ("ratio", float("nan"), "is not a finite number"),
        ("count", 2**32, "is outside the uint range"),
        ("offset", -(2**31) - 1, "is outside the int range"),
    ],
)
def test_profile_alias_rejects_a_bad_fixed_value(tmp_path, name, value, expected):
    """A fixed value has the declared type and lies in its range or enum."""

    params = {"ms": 10, name: value}
    errors = _alias_problems(tmp_path, {"params": params})

    assert len(errors) == 1, errors
    assert "command alias 'go'" in errors[0]
    assert f"parameter '{name}'" in errors[0]
    assert expected in errors[0]


def test_profile_alias_accepts_values_on_the_limits(tmp_path):
    """Range limits and enum members are valid fixed values."""

    params = {
        "flag": False,
        "ms": 600,
        "count": 2**32 - 1,
        "offset": -(2**31),
        "ratio": 1,
        "label": "door",
        "mode": "fast",
    }

    assert _alias_problems(tmp_path, {"params": params}) == []


@pytest.mark.parametrize(
    "alias",
    [{}, {"params": {"flag": True}}, {"from_caller": ["flag"]}],
)
def test_profile_alias_requires_every_required_parameter(tmp_path, alias):
    """A required parameter is fixed by the alias or supplied by the caller."""

    errors = _alias_problems(tmp_path, alias)

    assert len(errors) == 1, errors
    assert "required parameter 'ms'" in errors[0]


def test_profile_alias_from_caller(tmp_path):
    """``from_caller`` names parameters of the command the alias does not fix."""

    assert _alias_problems(tmp_path, {"from_caller": ["ms", "flag"]}) == []

    unknown = _alias_problems(tmp_path, {"from_caller": ["ms", "ghost"]})
    assert len(unknown) == 1 and "unknown parameter 'ghost'" in unknown[0]

    both = _alias_problems(tmp_path, {"params": {"ms": 10}, "from_caller": ["ms"]})
    assert len(both) == 1 and "both fixed and supplied by the caller" in both[0]


def test_profile_failsafe_requires_a_failsafe_parameter(tmp_path):
    """A profile cannot default a failsafe on a type without that parameter."""

    profile_path = tmp_path / catalog.PROFILES_FILENAME
    document = {
        "schema_version": 1,
        "profiles": {
            "contact": {
                "label": "Contact",
                "type": "input",
                "failsafe": "off",
                "commands": {},
                "events": {},
            }
        },
    }
    profile_path.write_text(yaml.safe_dump(document, sort_keys=False), encoding="utf-8")

    with pytest.raises(contract.ContractError) as error:
        catalog.load_profiles(profile_path, catalog.collect_entity_types())

    assert "has no failsafe parameter" in str(error.value)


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

    entity_dir = write_entities(tmp_path, base_entity_type())
    device_path = write_device(tmp_path, base_device())
    out_dir = tmp_path / "gen"

    assert (
        generate.main(
            [
                str(device_path),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )

    topics_header = out_dir / cheader.topics_header_name()
    device_header = out_dir / cheader.device_header_name(
        contract.load_device(device_path, entities_dirs=[entity_dir])
    )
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
    assert "HQ_MQTT_TOPIC_COUNT 12u" in topics_text


def test_generated_meta_entities_json_parses(tmp_path):
    """The meta entities macro is a C string holding a valid JSON array."""

    out_dir = tmp_path / "gen"
    assert generate.main([str(DEVICES_DIR / "rgb_lamp.yaml"), "--out", str(out_dir)]) == 0
    text = (out_dir / "hq_contract_rgb_lamp.h").read_text(encoding="utf-8")
    match = re.search(
        r'^#define HQ_CONTRACT_RGB_LAMP_META_ENTITIES_JSON (".*")$',
        text,
        re.MULTILINE,
    )
    assert match, "the generated header carries the meta entities JSON macro"

    entities = json.loads(ast.literal_eval(match.group(1)))
    assert entities == [{"id": "light", "type": "rgb_light", "name": "Light"}]


def _reverse_keys(value):
    """Copy ``value`` with every mapping's keys in the opposite order."""

    if isinstance(value, dict):
        return {key: _reverse_keys(value[key]) for key in reversed(list(value))}
    if isinstance(value, list):
        return [_reverse_keys(item) for item in value]
    return value


def test_contract_revision_is_stable_and_emitted(tmp_path):
    """The contract revision is 8 hex digits, stable across loads, and emitted."""

    entity_dir = write_entities(tmp_path, base_entity_type())
    device_path = write_device(tmp_path, base_device())

    first = contract.load_device(device_path, entities_dirs=[entity_dir])
    second = contract.load_device(device_path, entities_dirs=[entity_dir])

    rev = first.contract_rev
    assert len(rev) == 8
    assert all(char in "0123456789abcdef" for char in rev)
    assert second.contract_rev == rev

    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [
                str(device_path),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )
    text = (out_dir / "hq_contract_demo_device.h").read_text(encoding="utf-8")
    assert f'#define HQ_CONTRACT_DEMO_DEVICE_REV "{rev}"' in text
    assert f"#define HQ_CONTRACT_DEMO_DEVICE_REV_U32 0x{rev}u" in text


def test_contract_revision_is_stable_across_key_order(tmp_path):
    """Reordering mapping keys of the documents does not change the revision."""

    original_dir = tmp_path / "original"
    entity_dir = write_entities(original_dir, base_entity_type())
    device_path = write_device(original_dir, base_device())
    original = contract.load_device(device_path, entities_dirs=[entity_dir])

    reordered_dir = tmp_path / "reordered"
    reordered_entity_dir = write_entities(reordered_dir, _reverse_keys(base_entity_type()))
    reordered_path = write_device(reordered_dir, _reverse_keys(base_device()))
    reordered = contract.load_device(reordered_path, entities_dirs=[reordered_entity_dir])

    assert reordered.contract_rev == original.contract_rev


def test_contract_revision_changes_with_a_referenced_entity_type(tmp_path):
    """Only a change of a referenced entity type changes the revision."""

    entity_dir = write_entities(tmp_path, base_entity_type())
    device_path = write_device(tmp_path, base_device())
    original = contract.load_device(device_path, entities_dirs=[entity_dir]).contract_rev

    unrelated = base_entity_type()
    unrelated["type"]["id"] = "unrelated_type"
    write_entity_type(entity_dir, unrelated, name="unrelated_type")
    assert (
        contract.load_device(device_path, entities_dirs=[entity_dir]).contract_rev
        == original
    )

    changed = base_entity_type()
    changed["state"].append({"id": "extra", "type": "bool"})
    write_entity_type(entity_dir, changed)
    assert (
        contract.load_device(device_path, entities_dirs=[entity_dir]).contract_rev
        != original
    )


def _revision_of(tmp_path) -> str:
    entity_dir = write_entities(tmp_path, base_entity_type())
    path = write_device(tmp_path, base_device())
    return contract.load_device(path, entities_dirs=[entity_dir]).contract_rev


@pytest.mark.parametrize(
    "name, value",
    [
        ("CONTRACT_FORMAT_VERSION", 1000),
        ("STRING_DEFAULT_MAX_LENGTH", 48),
        ("DEFAULT_TPDO_EVENT_TIMER_MS", 2000),
        ("DEFAULT_TPDO_COB_IDS", (0x180, 0x280)),
        ("OUTPUT_DRIVING_COMMANDS", {"output": ("set",)}),
    ],
)
def test_contract_revision_covers_what_the_generator_adds(tmp_path, monkeypatch, name, value):
    original = _revision_of(tmp_path)
    assert _revision_of(tmp_path) == original

    monkeypatch.setattr(contract, name, value)
    assert _revision_of(tmp_path) != original


def test_contract_revision_covers_the_implicit_commands(tmp_path, monkeypatch):
    original = _revision_of(tmp_path)
    implicit = contract.implicit_commands()
    added = contract.Command(id="identify", description="Blink.")

    monkeypatch.setattr(contract, "implicit_commands", lambda: (*implicit, added))
    assert _revision_of(tmp_path) != original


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
    document["entities"].append(copy.deepcopy(document["entities"][0]))
    document["parameters"][0]["default"] = 999999
    message = invalid(document, tmp_path)

    assert "duplicate entity identifier 'light'" in message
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
    """A contract without state, events or parameters still compiles (only the implicit commands)."""

    bare_type = base_entity_type()
    bare_type["type"]["id"] = "bare_type"
    bare_type["state"] = []
    bare_type["events"] = []
    bare_type["commands"] = []
    bare_type["parameters"] = []
    entity_dir = write_entities(tmp_path, bare_type)
    document = base_device()
    document["entities"] = [{"id": "thing", "name": "Thing", "type": "bare_type"}]
    document["commands"] = []
    document["parameters"] = []
    device_path = write_device(tmp_path, document)
    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [
                str(device_path),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )

    source = tmp_path / "bare.c"
    source.write_text(
        '#include "hq_contract_demo_device.h"\n'
        "\n"
        "int main(void)\n"
        "{\n"
        "\tconst hq_contract_demo_device_meta_t *meta = hq_contract_demo_device_meta();\n"
        "\n"
        "\treturn (meta->command_count == 3u && meta->state_count == 0u &&\n"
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
            lambda document: document.update({"unknown": {}}),
            "Additional properties are not allowed",
            id="unknown-section",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"id": "Light"}),
            "does not match",
            id="identifier-pattern",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"state": []}),
            "Additional properties are not allowed",
            id="inline-state",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"events": []}),
            "Additional properties are not allowed",
            id="inline-events",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"type": "absent_type"}),
            "unknown entity type 'absent_type'",
            id="unknown-entity-type",
        ),
        pytest.param(
            lambda document: document["entities"][0].update({"description": "inline"}),
            "Additional properties are not allowed",
            id="inline-entity-description",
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
            lambda document: document["parameters"][0].update({"required": True}),
            "'required' is only meaningful on command parameters",
            id="required-on-parameter",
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


def test_version_1_device_document_is_rejected_with_the_version(tmp_path):
    """A stale version 1 descriptor fails validation naming its version."""

    document = base_device()
    document["schema_version"] = 1
    message = invalid(document, tmp_path)

    assert "schema_version 1" in message
    assert "version 1" in message
    assert "expected schema_version 2" in message


def test_entities_dir_is_searched_by_generate(tmp_path):
    """A product entity type next to its device resolves through --entities-dir."""

    entity_dir = write_entities(tmp_path, base_entity_type())
    device_path = write_device(tmp_path, base_device())
    out_dir = tmp_path / "gen"

    assert (
        generate.main(
            [
                str(device_path),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )
    assert (out_dir / "hq_contract_demo_device.h").is_file()


def test_repeatable_entities_dir_loads_types_from_every_directory(tmp_path):
    """--entities-dir is repeatable and every directory contributes types."""

    first_type = base_entity_type()
    first_type["type"]["id"] = "first_type"
    second_type = base_entity_type()
    second_type["type"]["id"] = "second_type"
    first_dir = tmp_path / "first"
    second_dir = tmp_path / "second"
    first_dir.mkdir()
    second_dir.mkdir()
    write_entity_type(first_dir, first_type, name="first_type")
    write_entity_type(second_dir, second_type, name="second_type")

    device = base_device()
    device["entities"] = [
        {"id": "one", "name": "One", "type": "first_type"},
        {"id": "two", "name": "Two", "type": "second_type"},
    ]
    device_path = write_device(tmp_path, device)
    out_dir = tmp_path / "gen"

    assert (
        generate.main(
            [
                str(device_path),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(first_dir),
                "--entities-dir",
                str(second_dir),
            ]
        )
        == 0
    )
    text = (out_dir / "hq_contract_demo_device.h").read_text(encoding="utf-8")
    assert "HQ_CONTRACT_DEMO_DEVICE_ENTITY_ONE = 0" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_ENTITY_TWO = 1" in text


def test_validate_cli_accepts_entities_dir(tmp_path, capsys):
    """The contracts gate resolves types from a supplied entity directory too."""

    contracts_dir = tmp_path / "contracts"
    (contracts_dir / "devices").mkdir(parents=True)
    shutil.copy(MQTT_CONTRACT, contracts_dir / "mqtt.asyncapi.yaml")
    entity_dir = write_entities(tmp_path, base_entity_type())
    write_device(contracts_dir / "devices", base_device())

    assert (
        validate.main(
            ["--contracts", str(contracts_dir), "--entities-dir", str(entity_dir)]
        )
        == 0
    )
    assert "ok:" in capsys.readouterr().out


def test_validate_cli_prefers_an_extra_entities_dir_over_the_contracts_tree(
    tmp_path, capsys
):
    """The gate resolves a shadowed type the way the generator does."""

    contracts_dir = tmp_path / "contracts"
    shutil.copytree(DEVICES_DIR, contracts_dir / "devices")
    shutil.copytree(ENTITIES_DIR, contracts_dir / "entities")
    shutil.copy(MQTT_CONTRACT, contracts_dir / "mqtt.asyncapi.yaml")

    shadow = base_entity_type()
    shadow["type"]["id"] = "rgb_light"
    shadow["integration"] = {
        "component": "light",
        "power": "power",
        "power_command": "absent_command",
    }
    extra_dir = tmp_path / "extra"
    extra_dir.mkdir()
    write_entity_type(extra_dir, shadow, name="rgb_light")

    assert (
        validate.main(
            ["--contracts", str(contracts_dir), "--entities-dir", str(extra_dir)]
        )
        == 1
    )
    assert (
        "integration.power_command 'absent_command' is not a command"
        in capsys.readouterr().err
    )


def test_generate_prefers_an_extra_entities_dir_over_the_shipped_one(tmp_path):
    """An extra --entities-dir shadows a type of contracts/entities/."""

    shadow = base_entity_type()
    shadow["type"]["id"] = "rgb_light"
    shadow["state"] = [{"id": "power", "type": "bool"}, {"id": "glow", "type": "uint"}]
    extra_dir = tmp_path / "extra"
    extra_dir.mkdir()
    write_entity_type(extra_dir, shadow, name="rgb_light")
    out_dir = tmp_path / "gen"

    assert (
        generate.main(
            [
                str(DEVICES_DIR / "rgb_lamp.yaml"),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(extra_dir),
            ]
        )
        == 0
    )
    lamp = (out_dir / "hq_contract_rgb_lamp.h").read_text(encoding="utf-8")
    assert "HQ_CONTRACT_RGB_LAMP_STATE_LIGHT_GLOW = 1" in lamp
    assert "HQ_CONTRACT_RGB_LAMP_STATE_LIGHT_BRIGHTNESS" not in lamp


def test_generate_and_validate_resolve_a_duplicate_type_of_the_contracts_tree(
    tmp_path, capsys
):
    """A type redefined by a custom contracts tree shadows the shipped one in
    both tools, without an extra --entities-dir."""

    contracts_dir = tmp_path / "contracts"
    shutil.copytree(DEVICES_DIR, contracts_dir / "devices")
    shutil.copy(MQTT_CONTRACT, contracts_dir / "mqtt.asyncapi.yaml")
    tree_entities = contract.entities_dir_of(contracts_dir / "devices")
    tree_entities.mkdir()

    shadow = base_entity_type()
    shadow["type"]["id"] = "rgb_light"
    shadow["integration"] = {
        "component": "light",
        "power": "power",
        "power_command": "absent_command",
    }
    write_entity_type(tree_entities, shadow, name="rgb_light")

    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [str(contracts_dir / "devices" / "rgb_lamp.yaml"), "--out", str(out_dir)]
        )
        == 1
    )
    assert (
        "integration.power_command 'absent_command' is not a command"
        in capsys.readouterr().err
    )
    assert validate.main(["--contracts", str(contracts_dir)]) == 1
    assert (
        "integration.power_command 'absent_command' is not a command"
        in capsys.readouterr().err
    )


def test_validate_cli_resolves_a_repository_type_without_a_local_entities_dir(
    tmp_path, capsys
):
    """A custom tree without entities/ validates a device of a shipped type."""

    contracts_dir = tmp_path / "contracts"
    (contracts_dir / "devices").mkdir(parents=True)
    shutil.copy(MQTT_CONTRACT, contracts_dir / "mqtt.asyncapi.yaml")
    shutil.copy(DEVICES_DIR / "rgb_lamp.yaml", contracts_dir / "devices")

    assert validate.main(["--contracts", str(contracts_dir)]) == 0
    assert "ok:" in capsys.readouterr().out


def test_generate_resolves_each_device_from_its_own_contract_tree(tmp_path):
    """Two trees may define the same type differently; each device reads its own."""

    out_dir = tmp_path / "gen"
    for tree, field_id in (("first", "glow_first"), ("second", "glow_second")):
        tree_entities = tmp_path / tree / "entities"
        tree_entities.mkdir(parents=True)
        type_document = base_entity_type()
        type_document["state"] = [
            {"id": "power", "type": "bool"},
            {"id": field_id, "type": "uint"},
        ]
        write_entity_type(tree_entities, type_document)

        document = base_device()
        document["device"]["id"] = f"demo_{tree}"
        devices_dir = tmp_path / tree / "devices"
        devices_dir.mkdir(parents=True)
        write_device(devices_dir, document, name=f"demo_{tree}")

    assert (
        generate.main(
            [
                str(tmp_path / "first" / "devices" / "demo_first.yaml"),
                str(tmp_path / "second" / "devices" / "demo_second.yaml"),
                "--out",
                str(out_dir),
            ]
        )
        == 0
    )

    first = (out_dir / "hq_contract_demo_first.h").read_text(encoding="utf-8")
    second = (out_dir / "hq_contract_demo_second.h").read_text(encoding="utf-8")
    assert "HQ_CONTRACT_DEMO_FIRST_STATE_LIGHT_GLOW_FIRST = 1" in first
    assert "HQ_CONTRACT_DEMO_FIRST_STATE_LIGHT_GLOW_SECOND" not in first
    assert "HQ_CONTRACT_DEMO_SECOND_STATE_LIGHT_GLOW_SECOND = 1" in second
    assert "HQ_CONTRACT_DEMO_SECOND_STATE_LIGHT_GLOW_FIRST" not in second


def test_an_entity_description_comes_from_its_type(tmp_path):
    """The entity instance carries the description of the type it references."""

    entity_dir = write_entities(tmp_path, base_entity_type())
    device = contract.load_device(
        write_device(tmp_path, base_device()), entities_dirs=[entity_dir]
    )

    assert device.entities[0].description == "Entity type used by the generator tests."


# --------------------------------------------------------------------------
# Entity-scoped commands and parameters
# --------------------------------------------------------------------------


def test_entity_commands_and_parameters_are_scoped_to_the_instance(tmp_path):
    """Entity type commands/parameters get the entity prefix and a wire name."""

    entity_dir = write_entities(tmp_path, base_entity_type())
    device_path = write_device(tmp_path, base_device())
    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [
                str(device_path),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )

    text = (out_dir / "hq_contract_demo_device.h").read_text(encoding="utf-8")
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_LIGHT_SET_POWER = 4" in text
    assert '#define HQ_CONTRACT_DEMO_DEVICE_CMD_LIGHT_SET_POWER_ID "light.set_power"' in text
    assert '#define HQ_CONTRACT_DEMO_DEVICE_CMD_LIGHT_SET_POWER_PARAM_POWER_ID "power"' in text
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_LIGHT_SET_POWER_PARAM_POWER_REQUIRED true" in text
    assert '#define HQ_CONTRACT_DEMO_DEVICE_CMD_SET_POWER_ID "set_power"' in text
    assert "HQ_CONTRACT_DEMO_DEVICE_PARAM_LIGHT_TIMEOUT_MS_DEFAULT 1000u" in text
    assert '#define HQ_CONTRACT_DEMO_DEVICE_PARAM_LIGHT_TIMEOUT_MS_ID "timeout_ms"' in text
    assert "HQ_CONTRACT_DEMO_DEVICE_PARAM_TIMEOUT_MS_DEFAULT 1000u" in text
    assert '{"light.set_power", "Switch the entity.", 1u},' in text
    assert '{"light.timeout_ms", HQ_CONTRACT_DEMO_DEVICE_VALUE_UINT, "ms"},' in text


def test_configure_command_is_implicit_on_every_device(tmp_path):
    """Every device has the device-level configure command with its parameters."""

    entity_dir = write_entities(tmp_path, base_entity_type())
    device = contract.load_device(
        write_device(tmp_path, base_device()), entities_dirs=[entity_dir]
    )
    configure = next(command for command in device.commands if command.id == "configure")
    assert configure.wire_name == "configure"
    assert [(param.id, param.type, param.required) for param in configure.params] == [
        ("entity", "string", False),
        ("id", "string", True),
        ("value", "string", True),
    ]

    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [
                str(write_device(tmp_path, base_device())),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )
    text = (out_dir / "hq_contract_demo_device.h").read_text(encoding="utf-8")
    assert "#define HQ_CONTRACT_DEMO_DEVICE_CMD_CONFIGURE_ID \"configure\"" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_CONFIGURE_PARAM_COUNT 3u" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_CONFIGURE_PARAM_ENTITY_REQUIRED false" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_CONFIGURE_PARAM_ID_REQUIRED true" in text
    assert "HQ_CONTRACT_DEMO_DEVICE_CMD_CONFIGURE_PARAM_VALUE_REQUIRED true" in text


def test_contract_declaring_configure_is_rejected(tmp_path):
    """configure is reserved for the implicit device-level command."""

    document = base_device()
    document["commands"].append(
        {"id": "configure", "description": "Conflict with the implicit command."}
    )
    message = invalid(document, tmp_path)
    assert "configure" in message
    assert "duplicate command identifier 'configure'" in message

    entity_document = base_entity_type()
    entity_document["commands"].append(
        {"id": "configure", "description": "Conflict with the device command."}
    )
    assert "duplicate command identifier 'configure'" in invalid_entity_type(
        entity_document, tmp_path
    )


@pytest.mark.parametrize("command_id", ["game", "reset"])
def test_contract_declaring_an_implicit_command_is_rejected(tmp_path, command_id):
    document = base_device()
    document["commands"].append(
        {"id": command_id, "description": "Conflict with the implicit command."}
    )

    message = invalid(document, tmp_path)

    assert f"duplicate command identifier '{command_id}'" in message


def test_implicit_commands_are_in_every_header_and_in_the_catalogue(tmp_path):
    paths = sorted(DEVICES_DIR.glob("*.yaml"))
    catalog_path = tmp_path / "catalog.json"
    out_dir = tmp_path / "gen"
    assert generate.main([*map(str, paths), "--out", str(out_dir)]) == 0
    assert generate.main(["--catalog", str(catalog_path)]) == 0

    assert paths
    for path in paths:
        text = (out_dir / f"hq_contract_{path.stem}.h").read_text(encoding="utf-8")
        prefix = f"HQ_CONTRACT_{path.stem.upper()}_CMD"
        for name in ("configure", "game", "reset"):
            assert f'#define {prefix}_{name.upper()}_ID "{name}"' in text
        assert f"{prefix}_GAME_PARAM_ACTIVE_REQUIRED true" in text
        assert f"{prefix}_RESET_PARAM_COUNT 0u" in text

    commands = json.loads(catalog_path.read_text(encoding="utf-8"))["device_commands"]
    assert [command["id"] for command in commands] == ["configure", "game", "reset"]
    assert commands[1]["params"] == [{"id": "active", "type": "bool", "required": True}]
    assert "params" not in commands[2]

    document = yaml.safe_load(contract.MQTT_CONTRACT_PATH.read_text(encoding="utf-8"))
    assert document["channels"]["device_command"]["x-hq-implicit-commands"] == [
        command["id"] for command in commands
    ]


def test_reset_object_is_write_only_in_the_object_dictionary(tmp_path):
    od_source, index_header, _table = _generate_od_and_table(
        tmp_path / "out", DEVICES_DIR / "er_multi_io.yaml"
    )

    assert "HQ_CONTRACT_ER_MULTI_IO_CANOPEN_RESET_INDEX 0x2003u" in index_header
    block = re.search(r"\.o_2003_reset = \{\n(.*?)\n    \},", od_source, re.DOTALL)
    assert block is not None
    assert ".subIndex = 1,\n            .attribute = ODA_SDO_W," in block.group(1)


def test_command_wire_name_is_limited_to_48_characters(tmp_path):
    """A scoped wire name longer than HQ_INTEGRATION_COMMAND_NAME_MAX_LEN fails."""

    entity_document = base_entity_type()
    entity_document["commands"][0]["id"] = "c" * 40
    entity_dir = write_entities(tmp_path, entity_document)
    document = base_device()
    document["entities"][0]["id"] = "e" * 10
    message = invalid(document, tmp_path, entity_types=[entity_document])
    assert "longer than 48" in message

    # Exactly 48 characters (7 + '.' + 40) is accepted.
    document["entities"][0]["id"] = "abcdefg"
    device = contract.load_device(
        write_device(tmp_path, document, name="demo_device"),
        entities_dirs=[entity_dir],
    )
    assert device.entities[0].commands[0].wire_name == "abcdefg." + "c" * 40
    assert len(device.entities[0].commands[0].wire_name) == 48


def test_duplicate_scoped_command_and_parameter_symbols_are_rejected(tmp_path):
    """A device-level id that collides with a scoped C symbol is rejected."""

    document = base_device()
    document["commands"].append(
        {"id": "light_set_power", "description": "Collides with light.set_power."}
    )
    message = invalid(document, tmp_path)
    assert "duplicate command symbol 'CMD_LIGHT_SET_POWER'" in message

    document = base_device()
    document["parameters"].append(
        {"id": "light_timeout_ms", "type": "uint", "default": 1, "min": 0, "max": 5}
    )
    message = invalid(document, tmp_path)
    assert "duplicate parameter symbol 'PARAM_LIGHT_TIMEOUT_MS'" in message


def test_generated_headers_keep_the_consumed_entity_and_state_symbols(tmp_path):
    """The entity, state and integration symbols the consumers use are preserved."""

    out_dir = tmp_path / "gen"
    assert generate.main([str(DEVICES_DIR / "puzzle_rfid.yaml"), "--out", str(out_dir)]) == 0
    assert generate.main([str(DEVICES_DIR / "rgb_lamp.yaml"), "--out", str(out_dir)]) == 0

    puzzle = (out_dir / "hq_contract_puzzle_rfid.h").read_text(encoding="utf-8")
    assert "HQ_CONTRACT_PUZZLE_RFID_ENTITY_PUZZLE = 0" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_ENTITY_LOCK = 1" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_STATE_PUZZLE_STATE = 0" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_ENTITY_LOCK_KIND HQ_CONTRACT_PUZZLE_RFID_KIND_ACTUATOR" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_ENTITY_LOCK_EVENT_COUNT 0u" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_STATE_LOCK_ON = 4" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_STATE_LOCK_LEVEL = 5" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_STATE_LOCK_LEVEL_UNIT" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_CMD_PUZZLE_SOLVE_PARAM_REASON_DEFAULT_NAME" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_PARAM_TIMEOUT_MS_DEFAULT" in puzzle
    assert "HQ_CONTRACT_PUZZLE_RFID_PARAM_LOCK_TYPE_VALUES" in puzzle
    assert '.id = "lock_level"' in puzzle

    lamp = (out_dir / "hq_contract_rgb_lamp.h").read_text(encoding="utf-8")
    assert "HQ_CONTRACT_RGB_LAMP_ENTITY_LIGHT = 0" in lamp
    assert "HQ_CONTRACT_RGB_LAMP_STATE_LIGHT_POWER = 0" in lamp
    assert "HQ_CONTRACT_RGB_LAMP_STATE_LIGHT_BRIGHTNESS = 1" in lamp
    assert "HQ_CONTRACT_RGB_LAMP_INTEGRATION_ENTITY_COUNT 1u" in lamp
    assert "hq_contract_rgb_lamp_integration_entities" in lamp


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
    """The shipped entity types validate and match ESCAPE_ROOM_POC §4.1."""

    paths = sorted(
        path
        for path in ENTITIES_DIR.glob("*.yaml")
        if path.name != catalog.PROFILES_FILENAME
    )
    assert {path.stem for path in paths} == {
        "input",
        "output",
        "rfid_reader",
        "puzzle",
        "rgb_light",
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

    assert types["rgb_light"].kind == "actuator"
    assert [field.id for field in types["rgb_light"].state] == [
        "power",
        "brightness",
        "color",
    ]
    assert types["rgb_light"].light is not None
    assert types["rgb_light"].light.power == "power"
    assert types["rgb_light"].light.level == "brightness"
    assert types["rgb_light"].light.level_command == "set_brightness"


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
            # jsonschema words minLength differently across versions
            # ("is too short" / "should be non-empty"); match path and value.
            "type/name: ''",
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


_RANGE_CASES = [
    pytest.param("uint", {"default": 4294967296}, "default 4294967296 is outside", id="uint-default-overflow"),
    pytest.param("uint", {"min": -5}, "min -5 is outside", id="uint-negative-min"),
    pytest.param("uint", {"max": 1.5}, "max 1.5 is not an integer", id="uint-fractional-max"),
    pytest.param("uint", {"max": 4294967296}, "max 4294967296 is outside", id="uint-max-overflow"),
    pytest.param("int", {"default": 2147483648}, "default 2147483648 is outside", id="int-default-overflow"),
    pytest.param("int", {"min": -2147483649}, "min -2147483649 is outside", id="int-min-overflow"),
    pytest.param("int", {"max": 2147483648}, "max 2147483648 is outside", id="int-max-overflow"),
    pytest.param("int", {"min": 0.5}, "min 0.5 is not an integer", id="int-fractional-min"),
    pytest.param("float", {"min": float("-inf")}, "min -inf is not a finite number", id="float-infinite-min"),
    pytest.param("float", {"max": float("nan")}, "max nan is not a finite number", id="float-nan-max"),
]


def _set_value(item: dict, value_type: str, values: dict) -> None:
    """Retype ``item`` and give it only the range keys of ``values``."""

    for key in ("default", "min", "max"):
        item.pop(key, None)
    item.update({"type": value_type, **values})


@pytest.mark.parametrize("value_type, values, expected", _RANGE_CASES)
def test_device_value_outside_the_c_type_is_rejected(tmp_path, value_type, values, expected):
    """The generated C types hold every default and range limit of a parameter."""

    document = base_device()
    _set_value(document["parameters"][0], value_type, values)
    message = invalid(document, tmp_path)

    assert f"parameter 'timeout_ms': {expected}" in message


@pytest.mark.parametrize("value_type, values, expected", _RANGE_CASES)
def test_entity_type_value_outside_the_c_type_is_rejected(tmp_path, value_type, values, expected):
    """Entity types follow the same value ranges as device contracts."""

    document = base_entity_type()
    _set_value(document["parameters"][0], value_type, values)

    assert f"parameter 'timeout_ms': {expected}" in invalid_entity_type(document, tmp_path)


@pytest.mark.parametrize(
    "value_type, low, high",
    [("uint", 0, 4294967295), ("int", -2147483648, 2147483647)],
)
def test_limits_of_the_c_types_are_accepted(tmp_path, value_type, low, high):
    """The bounds themselves are valid values."""

    document = base_entity_type()
    _set_value(document["parameters"][0], value_type, {"default": high, "min": low, "max": high})

    entity_type.load_entity_type(write_entity_type(tmp_path, document))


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
    assert topics["device_command"].placeholders == (
        "site_id",
        "device_id",
        "name",
    )


def test_mqtt_contract_removes_the_puzzle_channels():
    """CAN nodes use child-device topics, not puzzle-specific channels."""

    mqtt = asyncapi.load_mqtt_contract(MQTT_CONTRACT)
    keys = {topic.key for topic in mqtt.topics}

    assert keys.isdisjoint({"puzzle_state", "puzzle_event", "puzzle_command"})
    assert all("/puzzle/" not in address for address in asyncapi.REQUIRED_ADDRESSES)


def test_mqtt_contract_version_follows_the_payload_change():
    """Removing the deprecated puzzle channels requires a new major version."""

    mqtt = asyncapi.load_mqtt_contract(MQTT_CONTRACT)

    assert mqtt.version == "3.0.0"


def mqtt_schema(name: str) -> dict:
    """One payload schema of the repository contract."""

    document = mqtt_document()
    return document["components"]["schemas"][name]


def test_mqtt_meta_payload_carries_identity_and_entity_instances():
    """``meta`` describes one firmware variant, so it has no timestamp."""

    schema = mqtt_schema("meta_payload")

    assert set(schema["required"]) == {
        "v",
        "device_type",
        "contract_rev",
        "fw_version",
        "entities",
    }
    assert schema["additionalProperties"] is False
    assert set(schema["properties"]) == {
        "v",
        "device_type",
        "contract_rev",
        "fw_version",
        "name",
        "via",
        "unsupported",
        "revision_mismatch",
        "entities",
    }
    entities = schema["properties"]["entities"]["items"]
    assert entities["required"] == ["id", "type"]
    assert set(entities["properties"]) == {"id", "type", "name"}


def test_mqtt_state_payload_is_one_document_per_device():
    """One retained message carries the state of every entity of the device."""

    schema = mqtt_schema("state_payload")

    assert set(schema["required"]) == {"v", "ts", "failsafe", "entities"}
    assert schema["additionalProperties"] is False
    assert set(schema["properties"]) == {
        "v", "ts", "failsafe", "entities", "params",
        "rejected_nodes", "oversize_state_nodes",
    }
    assert schema["properties"]["failsafe"]["type"] == "boolean"
    entities = schema["properties"]["entities"]
    assert entities["type"] == "object"
    assert entities["additionalProperties"]["type"] == "object"
    assert entities["additionalProperties"]["additionalProperties"] is True
    assert schema["properties"]["params"]["additionalProperties"] is True


def mqtt_payload_validator(name: str) -> jsonschema.Draft202012Validator:
    """Validator of one payload schema of the repository contract."""

    return jsonschema.Draft202012Validator(mqtt_schema(name))


# --------------------------------------------------------------------------
# The documents the Node-RED bridge publishes
# --------------------------------------------------------------------------

#: The unit suite of the bridge: it drives hq_nodered over the mqtt_app double
#: and, run with ``--dump-payloads <dir>``, writes the documents it publishes
#: into that directory exactly as the transport was given them.
NODERED_TEST_BINARY = "hq_nodered_tests"


@pytest.fixture(scope="module")
def nodered_payloads(tmp_path_factory) -> dict[str, dict]:
    """The event documents hq_nodered emits, keyed by scenario.

    The schema of the contract is validated here against the documents the C
    implementation actually publishes, so a member the schema requires, a type,
    a constant or the shape of a document cannot drift apart from the firmware
    without failing this suite.
    """

    if shutil.which("cmake") is None or shutil.which("cc") is None:
        pytest.skip("cmake and a C compiler are required to build the bridge")

    work = tmp_path_factory.mktemp("nodered_payloads")
    build = work / "build"
    # The ESP-IDF the pipeline exports for the firmware build must not turn the
    # configure of the host build into a firmware one.
    env = {k: v for k, v in os.environ.items() if k != "IDF_PATH"}
    configure = subprocess.run(
        [
            "cmake",
            "-S",
            str(REPO_ROOT),
            "-B",
            str(build),
            f"-DCMAKE_TOOLCHAIN_FILE={REPO_ROOT / 'cmake' / 'posix.cmake'}",
            "-DCONFIG_HQ_PLATFORM_POSIX=y",
            f"-DHQ_DEFCONFIG={REPO_ROOT / 'defconfig' / 'posix.defconfig'}",
            "-DHQ_BUILD_TESTS=ON",
            "-DHQ_BUILD_EXAMPLES=OFF",
        ],
        capture_output=True,
        text=True,
        env=env,
        check=False,
    )
    assert configure.returncode == 0, configure.stdout + configure.stderr

    built = subprocess.run(
        ["cmake", "--build", str(build), "--target", NODERED_TEST_BINARY],
        capture_output=True,
        text=True,
        env=env,
        check=False,
    )
    assert built.returncode == 0, built.stdout + built.stderr

    dump = work / "payloads"
    dump.mkdir()
    dumped = subprocess.run(
        [str(build / "tests" / NODERED_TEST_BINARY), "--dump-payloads", str(dump)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert dumped.returncode == 0, dumped.stdout + dumped.stderr

    documents = {
        path.stem: json.loads(path.read_text(encoding="utf-8"))
        for path in sorted(dump.glob("*.json"))
    }
    assert set(documents) == {
        "event_with_data",
        "event_without_data",
        "health_with_heap",
        "health_without_heap",
    }
    return documents


def test_mqtt_event_payload_accepts_the_document_the_bridge_publishes(
    nodered_payloads,
):
    """The documents hq_nodered emits are instances of the `event_payload` schema."""

    schema = mqtt_schema("event_payload")

    assert set(schema["required"]) == {"v", "ts", "seq", "event_id", "entity", "name"}
    assert schema["additionalProperties"] is False
    assert set(schema["properties"]) == {
        "v",
        "ts",
        "seq",
        "event_id",
        "entity",
        "name",
        "data",
    }

    validator = mqtt_payload_validator("event_payload")
    # The two documents the bridge publishes: an event with its `data` object
    # and an event without one, which is valid as well.
    with_data = nodered_payloads["event_with_data"]
    without_data = nodered_payloads["event_without_data"]
    validator.validate(with_data)
    validator.validate(without_data)
    assert set(without_data) == set(schema["required"])
    assert set(with_data) == set(schema["required"]) | {"data"}
    assert isinstance(with_data["data"], dict)

    # The schema is closed: a member the contract does not name is refused,
    # and so is a document that lost one the contract requires.
    with pytest.raises(jsonschema.ValidationError):
        validator.validate({**without_data, "extra": True})
    with pytest.raises(jsonschema.ValidationError):
        validator.validate(
            {key: value for key, value in with_data.items() if key != "event_id"}
        )


def test_mqtt_health_payload_accepts_the_document_the_bridge_publishes(
    nodered_payloads,
):
    """The health documents hq_nodered emits are health_payload instances."""

    schema = mqtt_schema("health_payload")

    assert set(schema["required"]) == {"v", "ts", "uptime_ms", "reconnects"}
    assert schema["additionalProperties"] is False
    assert set(schema["properties"]) == {
        "v",
        "ts",
        "uptime_ms",
        "reconnects",
        "free_heap_bytes",
        "fw_version",
        "rssi_dbm",
    }

    validator = mqtt_payload_validator("health_payload")
    # A platform that reports a free heap: the optional member is present.
    with_heap = nodered_payloads["health_with_heap"]
    validator.validate(with_heap)
    assert set(with_heap) == set(schema["required"]) | {"free_heap_bytes"}
    assert isinstance(with_heap["free_heap_bytes"], int)

    # A platform without a heap statistic: the member is absent, the document
    # still satisfies the required set.
    without_heap = nodered_payloads["health_without_heap"]
    validator.validate(without_heap)
    assert set(without_heap) == set(schema["required"])

    # The schema is closed, and `reconnects` is required: a document that
    # lost it is a document the contract refuses.
    with pytest.raises(jsonschema.ValidationError):
        validator.validate(
            {key: value for key, value in without_heap.items() if key != "reconnects"}
        )
    with pytest.raises(jsonschema.ValidationError):
        validator.validate({**without_heap, "extra": True})


def test_mqtt_contract_documents_entity_scoped_command_names():
    """A command of an entity instance is addressed as <entity>.<command>."""

    document = mqtt_document()

    channel = document["channels"]["device_command"]
    assert "<entity>.<command>" in channel["description"]
    parameter = document["components"]["parameters"]["command_name"]
    assert "<entity>.<command>" in parameter["description"]
    assert parameter["examples"] == ["out1.set", "configure"]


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
            lambda document: document["channels"]["device_state"].update({"deprecated": "yes"}),
            "'deprecated' must be a boolean",
            id="wrong-deprecated",
        ),
        pytest.param(
            lambda document: document["components"]["messages"]["meta"]["payload"].update(
                {"$ref": "#/components/schemas/absent"}
            ),
            "payload references the unknown schema",
            id="unknown-payload-schema",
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
# Entity descriptor table
# --------------------------------------------------------------------------


def test_entity_table_compiles_and_describes_all_eight_instances(tmp_path):
    out_dir = tmp_path / "gen"
    assert (
        generate.main([str(DEVICES_DIR / "er_multi_io.yaml"), "--out", str(out_dir)])
        == 0
    )
    source = tmp_path / "entity_table.c"
    source.write_text(
        "#define HQ_CONTRACT_ENTITY_TABLE\n"
        '#include "hq_contract_er_multi_io.h"\n'
        "#include <string.h>\n"
        "int main(void)\n"
        "{\n"
        "\tconst hq_entity_device_desc_t *device = &hq_contract_er_multi_io_entity_table;\n"
        "\tconst hq_entity_desc_t *out;\n"
        "\tconst hq_entity_desc_t *in;\n"
        "\tif (device->entity_count != 8u) return 1;\n"
        "\tout = &device->entities[0];\n"
        "\tin = &device->entities[4];\n"
        "\tif (strcmp(out->id, \"out1\") || strcmp(out->type, \"output\")) return 2;\n"
        "\tif (out->state_count != 2u || out->state[1].type != HQ_ENTITY_VALUE_UINT) return 3;\n"
        "\tif (out->state[1].min.as.uint_value != 0u ||\n"
        "\t    out->state[1].max.as.uint_value != 100u) return 4;\n"
        "\tif (out->command_count != 2u || out->commands[0].param_count != 2u) return 5;\n"
        "\tif (strcmp(out->commands[0].id, \"set\") ||\n"
        "\t    strcmp(out->commands[0].wire_name, \"out1.set\")) return 6;\n"
        "\tif (!out->commands[0].params[0].required ||\n"
        "\t    out->commands[0].params[1].max.as.uint_value != 100u) return 7;\n"
        "\tif (out->parameter_count != 2u ||\n"
        "\t    out->parameters[0].default_value.type != HQ_ENTITY_VALUE_BOOL ||\n"
        "\t    out->parameters[0].default_value.as.boolean) return 8;\n"
        "\tif (out->parameters[1].default_value.type != HQ_ENTITY_VALUE_ENUM ||\n"
        "\t    strcmp(out->parameters[1].default_value.as.string, \"off\") ||\n"
        "\t    out->parameters[1].enum_value_count != 3u) return 9;\n"
        "\tif (in->event_count != 2u || strcmp(in->events[0], \"activated\")) return 10;\n"
        "\tif (in->parameters[1].default_value.as.uint_value != 50u ||\n"
        "\t    in->parameters[1].max.as.uint_value != 5000u) return 11;\n"
        "\tif (device->command_count != 3u ||\n"
        "\t    strcmp(device->commands[0].wire_name, \"configure\") ||\n"
        "\t    device->commands[0].param_count != 3u ||\n"
        "\t    strcmp(device->commands[1].wire_name, \"game\") ||\n"
        "\t    device->commands[1].param_count != 1u ||\n"
        "\t    strcmp(device->commands[2].wire_name, \"reset\") ||\n"
        "\t    device->commands[2].param_count != 0u) return 12;\n"
        "\tif (!out->commands[0].drives_output ||\n"
        "\t    !out->commands[1].drives_output ||\n"
        "\t    device->commands[0].drives_output ||\n"
        "\t    device->commands[1].drives_output ||\n"
        "\t    device->commands[2].drives_output) return 13;\n"
        "\treturn 0;\n"
        "}\n",
        encoding="utf-8",
    )
    binary = tmp_path / "entity_table"
    _compile(source, [out_dir, ENTITY_INCLUDE], binary)
    assert subprocess.run([str(binary)], check=False).returncode == 0


def test_entity_table_supports_signed_float_string_and_empty_arrays(tmp_path):
    entity_document = base_entity_type()
    entity_document["state"] = [
        {"id": "signed", "type": "int", "default": -7, "min": -10, "max": 10},
        {"id": "ratio", "type": "float", "default": 1.5, "min": 0.0, "max": 2.5},
        {"id": "label", "type": "string", "default": "hello"},
    ]
    entity_document["events"] = []
    entity_document["commands"] = [
        {"id": "noop", "description": "No parameters.", "params": []}
    ]
    entity_document["parameters"] = []
    entity_dir = write_entities(tmp_path, entity_document)
    document = base_device()
    document["entities"] = [{"id": "thing", "name": "Thing", "type": "demo_type"}]
    document["commands"] = []
    document["parameters"] = []
    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [
                str(write_device(tmp_path, document)),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )
    source = tmp_path / "scalar_entity_table.c"
    source.write_text(
        "#define HQ_CONTRACT_ENTITY_TABLE\n"
        '#include "hq_contract_demo_device.h"\n'
        "#include <string.h>\n"
        "int main(void)\n"
        "{\n"
        "\tconst hq_entity_device_desc_t *device = &hq_contract_demo_device_entity_table;\n"
        "\tconst hq_entity_desc_t *entity = &device->entities[0];\n"
        "\tif (entity->state[0].default_value.as.int_value != -7 ||\n"
        "\t    entity->state[0].min.as.int_value != -10 ||\n"
        "\t    entity->state[0].max.as.int_value != 10) return 1;\n"
        "\tif (entity->state[1].default_value.as.float_value != 1.5f ||\n"
        "\t    entity->state[1].min.as.float_value != 0.0f ||\n"
        "\t    entity->state[1].max.as.float_value != 2.5f) return 2;\n"
        "\tif (strcmp(entity->state[2].default_value.as.string, \"hello\")) return 3;\n"
        "\tif (entity->events != NULL || entity->event_count != 0u) return 4;\n"
        "\tif (entity->commands[0].params != NULL ||\n"
        "\t    entity->commands[0].param_count != 0u) return 5;\n"
        "\tif (entity->parameters != NULL || entity->parameter_count != 0u ||\n"
        "\t    device->parameters != NULL || device->parameter_count != 0u) return 6;\n"
        "\treturn 0;\n"
        "}\n",
        encoding="utf-8",
    )
    binary = tmp_path / "scalar_entity_table"
    _compile(source, [out_dir, ENTITY_INCLUDE], binary)
    assert subprocess.run([str(binary)], check=False).returncode == 0


def test_repository_entity_tables_can_share_one_translation_unit(tmp_path):
    out_dir = tmp_path / "gen"
    contracts = sorted(DEVICES_DIR.glob("*.yaml"))
    assert generate.main([str(path) for path in contracts] + ["--out", str(out_dir)]) == 0
    source = tmp_path / "entity_tables.c"
    source.write_text(
        "#define HQ_CONTRACT_ENTITY_TABLE\n"
        '#include "hq_contract_er_multi_io.h"\n'
        '#include "hq_contract_puzzle_rfid.h"\n'
        '#include "hq_contract_rgb_lamp.h"\n'
        "int main(void)\n"
        "{\n"
        "\treturn (hq_contract_er_multi_io_entity_table.entity_count == 8u &&\n"
        "\t\thq_contract_puzzle_rfid_entity_table.entity_count > 0u &&\n"
        "\t\thq_contract_rgb_lamp_entity_table.entity_count > 0u) ? 0 : 1;\n"
        "}\n",
        encoding="utf-8",
    )
    binary = tmp_path / "entity_tables"
    _compile(source, [out_dir, ENTITY_INCLUDE], binary)
    assert subprocess.run([str(binary)], check=False).returncode == 0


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
    entity_document = base_entity_type()
    entity_document["state"].append(
        {"id": "level", "type": "uint", "min": 0, "max": 10}
    )
    entity_document["integration"] = {
        "component": "light",
        "power": "power",
        "power_command": "set_power",
        "level": "level",
        "level_command": "set_power",
    }
    mutation(entity_document["integration"])
    entity_dir = write_entities(tmp_path, entity_document)
    device_path = write_device(tmp_path, base_device())
    with pytest.raises(contract.ContractError) as error:
        contract.load_device(device_path, entities_dirs=[entity_dir])
    assert message in str(error.value)


def test_unbuildable_integration_table_breaks_only_opt_in_consumers(tmp_path):
    entity_document = base_entity_type()
    entity_document["type"]["id"] = "environment"
    entity_document["state"] = [{"id": "humidity_percent", "type": "uint"}]
    entity_document["events"] = []
    entity_document["commands"] = []
    entity_document["parameters"] = []
    entity_dir = write_entities(tmp_path, entity_document)
    document = base_device()
    document["entities"] = [
        {"id": "environment_sensor", "name": "Env", "type": "environment"}
    ]
    out_dir = tmp_path / "gen"
    assert (
        generate.main(
            [
                str(write_device(tmp_path, document)),
                "--out",
                str(out_dir),
                "--entities-dir",
                str(entity_dir),
            ]
        )
        == 0
    )
    header = (out_dir / "hq_contract_demo_device.h").read_text(encoding="utf-8")
    assert '#error "integration entity table:' in header
    include = REPO_ROOT / "src" / "integrations" / "hq_integration" / "include"
    plain = tmp_path / "plain.c"
    plain.write_text('#include "hq_contract_demo_device.h"\nint main(void){return 0;}\n', encoding="utf-8")
    _compile(plain, [out_dir, include], tmp_path / "plain")  # does not opt in: fine


def test_integration_table_rejects_clashes(tmp_path):
    entity_dir = tmp_path / "entities"
    entity_dir.mkdir()
    both = base_entity_type()
    both["type"]["id"] = "clash_type"
    both["state"] = [
        {"id": "lock_state", "type": "uint"},
        {"id": "state", "type": "uint"},
    ]
    both["events"] = []
    both["commands"] = []
    both["parameters"] = []
    write_entity_type(entity_dir, both, name="clash_type")

    doc = base_device()
    doc["entities"] = [
        {"id": "door", "name": "D", "type": "clash_type"},
        {"id": "door_lock", "name": "L", "type": "clash_type"},
    ]
    device = contract.parse_device(doc, "demo_device.yaml", entities_dirs=[entity_dir])
    with pytest.raises(contract.ContractError, match="occurs twice"):
        cheader.integration_entities(device)

    values_type = base_entity_type()
    values_type["type"]["id"] = "values_type"
    values_type["state"] = [{"id": "values", "type": "uint"}]
    values_type["events"] = []
    values_type["commands"] = []
    values_type["parameters"] = []
    write_entity_type(entity_dir, values_type, name="values_type")
    doc["entities"] = [{"id": "c", "name": "C", "type": "values_type"}]
    with pytest.raises(contract.ContractError, match="dict method"):
        cheader.integration_entities(
            contract.parse_device(doc, "demo_device.yaml", entities_dirs=[entity_dir])
        )


# --------------------------------------------------------------------------
# CANopen mapping
# --------------------------------------------------------------------------


def _canopen_device(tmp_path, document, entity_document=None):
    entity_dir = write_entities(tmp_path, entity_document or base_entity_type())
    return contract.parse_device(
        document, tmp_path / "demo_device.yaml", entities_dirs=[entity_dir]
    )


def _canopen_entry(mapping, index, subindex=1):
    return next(
        item
        for item in mapping.objects
        if item.index == index and item.subindex == subindex
    )


def test_canopen_identity_schema_and_default_product_code(tmp_path):
    document = base_device()
    document["canopen"] = {"vendor_id": 0x1234}
    device = _canopen_device(tmp_path, document)

    mapping = canopen_map.map_device(device)
    assert device.canopen is not None
    product_code = int(
        hashlib.sha256(device.id.encode("utf-8")).hexdigest()[:8], 16
    )
    assert device.canopen.product_code is None
    assert mapping.vendor_id == 0x1234
    assert mapping.product_code == product_code
    assert mapping.revision_number == int(device.contract_rev, 16)
    assert _canopen_entry(mapping, 0x1018).name == "vendor_id"
    assert _canopen_entry(mapping, 0x1018, 2).name == "product_code"

    document["canopen"]["product_code"] = 0x42
    overridden = canopen_map.map_device(_canopen_device(tmp_path, document))
    assert overridden.product_code == 0x42


def test_canopen_product_code_does_not_depend_on_the_contract_content(tmp_path):
    """An edited contract stays the same product with another revision."""

    document = base_device()
    before = _canopen_device(tmp_path, document)
    document["parameters"] = [{"id": "added_ms", "type": "uint", "default": 5}]
    after = _canopen_device(tmp_path, document)
    old, new = canopen_map.map_device(before), canopen_map.map_device(after)

    assert old.revision_number != new.revision_number
    assert old.product_code == new.product_code
    for device, mapping in ((before, old), (after, new)):
        source = gateway_table.render_gateway_table([device])
        assert f".product_code = 0x{old.product_code:08X}u" in source
        assert f".revision = 0x{mapping.revision_number:08X}u" in source


@pytest.mark.parametrize(
    "canopen, expected",
    [
        ({"vendor_id": -1}, "less than the minimum"),
        ({"product_code": 2**32}, "greater than the maximum"),
        ({"serial": 1}, "Additional properties are not allowed"),
    ],
)
def test_canopen_identity_schema_rejects_invalid_values(tmp_path, canopen, expected):
    document = base_device()
    document["canopen"] = canopen
    assert expected in invalid(document, tmp_path)


def test_canopen_mapping_derives_all_indices_from_declaration_order(tmp_path):
    device = _canopen_device(tmp_path, base_device())
    mapping = canopen_map.map_device(device)

    assert mapping == canopen_map.map_device(device)
    assert _canopen_entry(mapping, 0x2000).name == "liveness_timeout"
    assert _canopen_entry(mapping, 0x2001).name == "game_active"
    assert _canopen_entry(mapping, 0x2002).name == "failsafe"
    assert _canopen_entry(mapping, 0x2003).name == "reset"
    assert _canopen_entry(mapping, 0x2003).access == "wo"
    assert _canopen_entry(mapping, 0x2100).wire_name == "light.power"
    assert _canopen_entry(mapping, 0x2100, 2).wire_name == "light.mode"

    triggers = [
        item for item in mapping.objects if item.kind == "command" and item.member == "trigger"
    ]
    assert [(item.wire_name, item.index) for item in triggers] == [
        ("set_power", 0x2200),
        ("light.set_power", 0x2201),
    ]
    assert all(item.wire_name != "configure" for item in triggers)
    parameters = [item for item in mapping.objects if item.kind == "parameter"]
    assert [(item.wire_name, item.index) for item in parameters] == [
        ("timeout_ms", 0x2300),
        ("light.timeout_ms", 0x2301),
    ]

    assert not any(0x2400 <= item.index < 0x2500 for item in mapping.objects)
    assert [(event.id, event.code) for event in mapping.events] == [("state_changed", 1)]

    assert [tpdo.event_fifo for tpdo in mapping.tpdos] == [False, True]
    tpdo = mapping.tpdos[0]
    assert (tpdo.entity, tpdo.number, tpdo.cob_id, tpdo.size) == ("light", 1, 0x180, 2)
    assert (tpdo.communication_index, tpdo.mapping_index) == (0x1800, 0x1A00)
    assert [entry.offset for entry in tpdo.entries] == [0, 1]
    assert all(entry.object.kind == "state" for entry in tpdo.entries)
    assert all(
        entry.object.kind not in {"command", "parameter"}
        for tpdo in mapping.tpdos
        for entry in tpdo.entries
    )


def test_canopen_uid_state_fills_a_tpdo_of_its_own():
    device = contract.load_device(DEVICES_DIR / "er_rfid_node.yaml")
    mapping = canopen_map.map_device(device)

    present, uid, _fifo = mapping.tpdos
    assert (present.entity, present.size, uid.entity, uid.size) == ("rfid", 1, "rfid", 8)
    assert [entry.object.member for entry in present.entries] == ["present"]
    assert [(e.object.member, e.object.data_type, e.object.size) for e in uid.entries] == [
        ("uid", "octet_string", 8)
    ]
    detected, removed = mapping.events
    assert (detected.id, detected.code) == ("tag_detected", 1)
    assert [(f.id, f.data_type, f.offset, f.size) for f in detected.data] == [
        ("uid", "octet_string", 0, 8)
    ]
    assert (removed.id, removed.code, removed.data) == ("tag_removed", 2, ())


def test_canopen_uid_tpdos_have_distinct_index_header_names():
    device = contract.load_device(DEVICES_DIR / "er_rfid_node.yaml")
    documents = canopen_od.render_object_dictionary(device)
    header = documents[canopen_od.canopen_header_name(device)]

    names = re.findall(r"#define (\w+) ", header)
    assert len(names) == len(set(names))
    assert "HQ_CONTRACT_ER_RFID_NODE_CANOPEN_ENTITY_RFID_UID_TPDO_NUMBER 2u" in header
    assert "HQ_CONTRACT_ER_RFID_NODE_CANOPEN_ENTITY_RFID_TPDO_UID_SIZE 8u" in header


def test_canopen_event_only_entity_has_no_tpdo_of_its_own(tmp_path):
    """An entity without state gets no TPDO: its events use the FIFO, 8 bytes."""
    entity = base_entity_type()
    entity["state"] = []
    entity["events"] = [{"id": "tag", "data": [{"id": "uid", "type": "string"}]}]
    entity["commands"] = []
    entity["parameters"] = []
    device = _canopen_device(tmp_path, base_device(), entity)

    mapping = canopen_map.map_device(device)
    assert [tpdo.event_fifo for tpdo in mapping.tpdos] == [True]
    assert [(f.id, f.size) for f in mapping.events[0].data] == [("uid", 8)]


def test_canopen_rejects_an_event_data_field_named_event_id(tmp_path):
    entity = base_entity_type()
    entity["events"] = [{"id": "tag", "data": [{"id": "event_id", "type": "uint"}]}]
    device = _canopen_device(tmp_path, base_device(), entity)

    with pytest.raises(contract.ContractError, match="the gateway adds"):
        canopen_map.map_device(device)


def test_canopen_event_fifo_has_an_object_and_a_tpdo_of_its_own():
    device = contract.load_device(REPO_ROOT / "contracts" / "devices" / "er_rfid_node.yaml")
    mapping = canopen_map.map_device(device)

    members = [obj.member for obj in mapping.objects if obj.index == 0x2004]
    assert members == [
        "seq", "entity", "code", "length", "data", "ack", "newest", "lost", "boot_id"
    ]
    fifo = mapping.tpdos[-1]
    assert fifo.event_fifo and (fifo.number, fifo.size) == (3, 6)
    assert [(entry.object.member, entry.offset) for entry in fifo.entries] == [
        ("newest", 0),
        ("lost", 4),
    ]


def test_canopen_device_without_events_has_no_event_fifo(tmp_path):
    device = _five_tpdo_device(tmp_path, [0x300])
    mapping = canopen_map.map_device(device)
    assert not any(tpdo.event_fifo for tpdo in mapping.tpdos)
    assert not any(obj.index == 0x2004 for obj in mapping.objects)


@pytest.mark.parametrize("count", [8, 9])
def test_canopen_rejects_more_tpdos_than_the_gateway_decodes(tmp_path, count):
    document = yaml.safe_load(
        (REPO_ROOT / "contracts" / "devices" / "er_multi_io.yaml").read_text()
    )
    document["entities"] = [
        {"id": f"in{n}", "name": f"Input {n}", "type": "input"} for n in range(count)
    ]
    document["device"]["id"] = "demo_device"
    device = _canopen_device(tmp_path, document)
    if count == 8:
        assert len(canopen_map.map_device(device).tpdos) == 9
        return
    with pytest.raises(contract.ContractError) as error:
        canopen_map.map_device(device)
    assert "at most 8" in str(error.value)


def test_canopen_rejects_non_uid_string_state(tmp_path):
    entity = base_entity_type()
    entity["state"].append({"id": "color", "type": "string"})
    device = _canopen_device(tmp_path, base_device(), entity)

    with pytest.raises(contract.ContractError) as error:
        canopen_map.map_device(device)
    assert "state 'color' is a string" in str(error.value)
    assert "only 'uid'" in str(error.value)
    assert "7 bytes" in str(error.value)


def test_canopen_rejects_state_that_does_not_fit_one_tpdo(tmp_path):
    entity = base_entity_type()
    entity["state"] = [{"id": f"value_{index}", "type": "uint"} for index in range(3)]
    entity["events"] = []
    device = _canopen_device(tmp_path, base_device(), entity)

    with pytest.raises(contract.ContractError, match="12 TPDO bytes"):
        canopen_map.map_device(device)


def test_canopen_rejects_event_data_over_eight_bytes(tmp_path):
    entity = base_entity_type()
    entity["state"] = []
    entity["events"] = [
        {
            "id": "large",
            "data": [
                {"id": "first", "type": "uint"},
                {"id": "second", "type": "uint"},
                {"id": "third", "type": "uint"},
            ],
        }
    ]
    device = _canopen_device(tmp_path, base_device(), entity)

    with pytest.raises(contract.ContractError) as error:
        canopen_map.map_device(device)
    assert "event 'large' needs 12 data bytes" in str(error.value)
    assert "at most 8" in str(error.value)


def _five_tpdo_device(tmp_path, extra_cob_ids=None):
    entity = base_entity_type()
    entity["state"] = [{"id": "power", "type": "bool"}]
    entity["events"] = []
    entity["commands"] = []
    entity["parameters"] = []
    document = base_device()
    document["entities"] = [
        {"id": f"entity_{index}", "name": f"Entity {index}", "type": "demo_type"}
        for index in range(5)
    ]
    if extra_cob_ids is not None:
        document["canopen"] = {"extra_tpdo_cob_ids": extra_cob_ids}
    return _canopen_device(tmp_path, document, entity)


def test_canopen_extra_cob_ids_are_required_beyond_four_tpdos(tmp_path):
    device = _five_tpdo_device(tmp_path)

    with pytest.raises(contract.ContractError) as error:
        canopen_map.map_device(device)
    assert "needs 5 TPDOs" in str(error.value)
    assert "extra_tpdo_cob_ids" in str(error.value)

    mapping = canopen_map.map_device(_five_tpdo_device(tmp_path / "ok", [0x300]))
    assert len(mapping.tpdos) == 5
    fifth = mapping.tpdos[-1]
    assert (fifth.number, fifth.cob_id) == (5, 0x300)
    assert (fifth.communication_index, fifth.mapping_index) == (0x1804, 0x1A04)


def test_canopen_extra_cob_ids_are_part_of_the_contract_revision(tmp_path):
    first = _five_tpdo_device(tmp_path / "a", [0x300])
    second = _five_tpdo_device(tmp_path / "b", [0x400])
    assert first.contract_rev != second.contract_rev
    assert first.canopen.extra_tpdo_cob_ids == (0x300,)


REJECTED_COB_ID_BASES = (
    (0x000, "reserved range"),
    (0x080, "reserved range"),
    (0x0C0, "reserved range"),
    (0x0FF, "reserved range"),
    (0x200, "reserved range"),
    (0x580, "reserved range"),
    (0x600, "reserved range"),
    (0x67F, "reserved range"),
    (0x700, "reserved range"),
    (0x780, "reserved range"),
    (0x7FF, "reserved range"),
    (0x540, "not node-ID aligned"),
    (0x6C0, "not node-ID aligned"),
    (0x301, "not node-ID aligned"),
    (0x800, "not an 11-bit CAN identifier"),
)


@pytest.mark.parametrize(("cob_id", "message"), REJECTED_COB_ID_BASES)
def test_canopen_extra_cob_ids_reject_reserved_misaligned_and_wide_bases(
    cob_id, message
):
    errors = canopen_map.validate_cob_id_bases(canopen_map.DEFAULT_TPDO_COB_IDS + (cob_id,))
    assert len(errors) == 1
    assert f"0x{cob_id:03X}" in errors[0] or str(cob_id) in errors[0]
    assert message in errors[0]


def test_canopen_extra_cob_ids_reject_duplicates(tmp_path):
    for bases in ([0x300, 0x300], [0x180, 0x300]):
        errors = canopen_map.validate_cob_id_bases(
            canopen_map.DEFAULT_TPDO_COB_IDS + tuple(bases)
        )
        assert any("used twice" in error for error in errors), bases
    with pytest.raises(contract.ContractError) as error:
        canopen_map.map_device(_five_tpdo_device(tmp_path, [0x280]))
    assert "used twice" in str(error.value)


def test_canopen_extra_cob_ids_accept_free_bases(tmp_path):
    mapping = canopen_map.map_device(_five_tpdo_device(tmp_path, [0x680]))
    assert [tpdo.cob_id for tpdo in mapping.tpdos] == [0x180, 0x280, 0x380, 0x480, 0x680]
    assert canopen_map.validate_cob_id_bases([0x100, 0x300, 0x400, 0x500, 0x680]) == []


def test_both_generators_give_the_same_error_for_a_bad_cob_id_base(tmp_path):
    for cob_id in (0x780, 0x540, 0x080):
        device = _five_tpdo_device(tmp_path / hex(cob_id), [cob_id])
        with pytest.raises(contract.ContractError) as map_error:
            canopen_map.map_device(device)
        with pytest.raises(contract.ContractError) as od_error:
            canopen_od.render_object_dictionary(device)
        with pytest.raises(contract.ContractError) as table_error:
            gateway_table.render_gateway_table([device])
        assert str(od_error.value) == str(map_error.value)
        assert str(table_error.value) == str(map_error.value)


def _event_timer_device(tmp_path, canopen=None):
    document = base_device()
    if canopen is not None:
        document["canopen"] = canopen
    return _canopen_device(tmp_path, document)


def _od_tpdo_timers(device):
    source = canopen_od.render_object_dictionary(device)["OD.c"]
    records = re.findall(
        r"\.COB_IDUsedByTPDO = .*?\.inhibitTime = (\w+),\s*\.eventTimer = (\w+)",
        source,
        flags=re.DOTALL,
    )
    assert records
    return set(records)


@pytest.mark.parametrize(
    ("canopen", "expected"),
    (
        (None, 1000),
        ({}, 1000),
        ({"tpdo_event_timer_ms": 0}, 0),
        ({"tpdo_event_timer_ms": 250}, 250),
        ({"tpdo_event_timer_ms": 65535}, 65535),
    ),
)
def test_canopen_od_writes_the_tpdo_event_timer(tmp_path, canopen, expected):
    device = _event_timer_device(tmp_path, canopen)

    assert _od_tpdo_timers(device) == {("0u", f"{expected}u")}


@pytest.mark.parametrize("value", (-1, 65536, 1.5, "1000"))
def test_canopen_tpdo_event_timer_out_of_range_is_rejected(tmp_path, value):
    with pytest.raises(contract.ContractError) as error:
        _event_timer_device(tmp_path, {"tpdo_event_timer_ms": value})
    assert "tpdo_event_timer_ms" in str(error.value)


def test_canopen_tpdo_event_timer_is_part_of_the_contract_revision(tmp_path):
    first = _event_timer_device(tmp_path / "a", {"tpdo_event_timer_ms": 500})
    second = _event_timer_device(tmp_path / "b", {"tpdo_event_timer_ms": 600})
    assert first.contract_rev != second.contract_rev


# --------------------------------------------------------------------------
# CANopen object dictionary generation
# --------------------------------------------------------------------------

CANOPEN_NODE = REPO_ROOT / "third_party" / "CANopenNode"
MULTI_IO_EXTRA_COB_IDS = (0x500, 0x300, 0x680, 0x400, 0x100)


def _generate_multi_io_od(out_dir: Path) -> None:
    arguments = [str(DEVICES_DIR / "er_multi_io.yaml"), "--canopen-od", str(out_dir)]
    assert generate.main(arguments) == 0


def test_canopen_od_cli_generates_multi_io_objects_and_constants(tmp_path, capsys):
    out_dir = tmp_path / "od"
    _generate_multi_io_od(out_dir)
    assert {path.name for path in out_dir.iterdir()} == {
        "OD.c",
        "OD.h",
        "hq_contract_er_multi_io_canopen.h",
    }
    source = (out_dir / "OD.c").read_text(encoding="utf-8")
    header = (out_dir / "OD.h").read_text(encoding="utf-8")
    constants = (out_dir / "hq_contract_er_multi_io_canopen.h").read_text(
        encoding="utf-8"
    )

    assert "#define OD_CNT_RPDO 4" in header
    assert "#define OD_CNT_TPDO 9" in header
    assert ".applicationObject1 = 0x21000108u" in source
    assert ".applicationObject2 = 0x21000220u" in source
    assert ".COB_IDUsedByTPDO = 0x00000400u" in source
    assert (
        "#define HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_OUT1_STATE_INDEX 0x2100u"
        in constants
    )
    assert (
        "#define HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_OUT1_STATE_ON_SUBINDEX 1u"
        in constants
    )
    assert (
        "#define HQ_CONTRACT_ER_MULTI_IO_CANOPEN_COMMAND_OUT1_SET_INDEX 0x2200u"
        in constants
    )
    assert (
        "#define HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_IN1_EVENT_ACTIVATED_CODE 1u"
        in constants
    )
    assert (
        "#define HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_OUT1_TPDO_LEVEL_OFFSET 1u"
        in constants
    )
    assert (
        "#define HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_IN4_TPDO_COB_ID_BASE 0x400u"
        in constants
    )
    assert "_TPDO_COB_ID 0x" not in constants
    assert "_CANOPEN_NODE_ID" not in constants.replace("_DEFAULT_NODE_ID", "")

    device = contract.load_device(DEVICES_DIR / "er_multi_io.yaml")
    assert device.canopen.extra_tpdo_cob_ids == MULTI_IO_EXTRA_COB_IDS
    assert canopen_od.render_object_dictionary(
        device
    ) == canopen_od.render_object_dictionary(device)


def test_canopen_od_writes_every_tpdo_cob_id_as_a_base(tmp_path):
    out_dir = tmp_path / "od"
    _generate_multi_io_od(out_dir)
    source = (out_dir / "OD.c").read_text(encoding="utf-8")
    values = [
        int(value, 16)
        for value in re.findall(r"\.COB_IDUsedByTPDO = (0x[0-9A-Fa-f]+)u", source)
    ]
    assert values
    assert all(value & 0x7F == 0 for value in values)
    assert set(MULTI_IO_EXTRA_COB_IDS) <= set(values)
    assert {0x180, 0x280, 0x380, 0x480} <= set(values)
    assert ".COB_IDUsedByTPDO = 0x00000181u" not in source


def test_canopen_node_id_cannot_be_fixed_at_generation_time(tmp_path, capsys):
    arguments = [
        str(DEVICES_DIR / "er_multi_io.yaml"),
        "--canopen-od",
        str(tmp_path / "od"),
        "--canopen-node-id",
        "2",
    ]
    with pytest.raises(SystemExit):
        generate.main(arguments)
    assert "--canopen-node-id" in capsys.readouterr().err
    with pytest.raises(TypeError):
        canopen_od.render_object_dictionary(
            contract.load_device(DEVICES_DIR / "er_multi_io.yaml"),
            node_id=2,
        )


def test_canopen_od_cmake_helper_generates_all_outputs(tmp_path):
    cmake = shutil.which("cmake")
    if cmake is None:
        pytest.skip("no CMake available")
    out_dir = tmp_path / "gen"
    project = tmp_path / "project"
    project.mkdir()
    (project / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.16)\n"
        "project(codegen_od_test C)\n"
        f"set(HQ_REPO_ROOT {json.dumps(str(REPO_ROOT))})\n"
        f"set(HQ_PYTHON_EXECUTABLE {json.dumps(sys.executable)})\n"
        f"set(HQ_CODEGEN_OUT_DIR {json.dumps(str(out_dir))} CACHE PATH '' FORCE)\n"
        "include(${HQ_REPO_ROOT}/cmake/codegen.cmake)\n"
        f"hq_codegen_canopen_od({json.dumps(str(DEVICES_DIR / 'er_multi_io.yaml'))} "
        "OD_SOURCES)\n"
        "add_custom_target(generate_od ALL DEPENDS ${OD_SOURCES})\n",
        encoding="utf-8",
    )
    build_dir = tmp_path / "build"
    configured = subprocess.run(
        [cmake, "-S", str(project), "-B", str(build_dir)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert configured.returncode == 0, configured.stdout + configured.stderr
    built = subprocess.run(
        [cmake, "--build", str(build_dir), "--target", "generate_od"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert built.returncode == 0, built.stdout + built.stderr
    generated_dir = out_dir / "canopen_er_multi_io"
    assert (generated_dir / "OD.c").is_file()
    assert (generated_dir / "OD.h").is_file()
    assert (generated_dir / "hq_contract_er_multi_io_canopen.h").is_file()


def test_canopen_od_multi_io_compiles_links_and_initializes_canopennode(tmp_path):
    out_dir = tmp_path / "od"
    _generate_multi_io_od(out_dir)
    driver_dir = tmp_path / "driver"
    driver_dir.mkdir()
    driver_target = (CANOPEN_NODE / "example" / "CO_driver_target.h").read_text(
        encoding="utf-8"
    )
    driver_target = driver_target.replace(
        "#ifdef __cplusplus",
        "#define CO_CONFIG_STORAGE 0\n"
        "#define CO_CONFIG_LEDS 0\n"
        "#define CO_CONFIG_LSS 0\n"
        "#define CO_CONFIG_SDO_CLI 0\n\n"
        "#ifdef __cplusplus",
        1,
    )
    (driver_dir / "CO_driver_target.h").write_text(driver_target, encoding="utf-8")

    source = tmp_path / "od_test.c"
    source.write_text(
        '#include "CANopen.h"\n'
        '#include "OD.h"\n'
        '#include "hq_contract_er_multi_io_canopen.h"\n'
        "#include <stdio.h>\n"
        "int main(void)\n"
        "{\n"
        "\tuint32_t heap = 0, err_info = 0, value = 0;\n"
        "\tuint8_t highest = 0;\n"
        "\tCO_t *co = CO_new(NULL, &heap);\n"
        "\tCO_ReturnError_t err;\n"
        "\tif (co == NULL) return 1;\n"
        "\terr = CO_CANinit(co, NULL, 500);\n"
        "\tif (err != CO_ERROR_NO) return 2;\n"
        "\terr = CO_CANopenInit(co, NULL, NULL, OD, NULL,\n"
        "\t\tCO_NMT_STARTUP_TO_OPERATIONAL, 500, 1000, 500, false, 1, &err_info);\n"
        "\tif (err != CO_ERROR_NO) {\n"
        "\t\tfprintf(stderr, \"CANopen init: %d, info: %lu\\n\", (int)err, (unsigned long)err_info);\n"
        "\t\treturn 3;\n"
        "\t}\n"
        "\terr = CO_CANopenInitPDO(co, co->em, OD, 1, &err_info);\n"
        "\tif (err != CO_ERROR_NO) {\n"
        "\t\tfprintf(stderr, \"PDO init: %d, info: %lu\\n\", (int)err, (unsigned long)err_info);\n"
        "\t\treturn 4;\n"
        "\t}\n"
        "\tif (OD_CNT_TPDO != 9) return 5;\n"
        "\tif (OD_get_u32(OD_ENTRY_H1A00, 1, &value, true) != ODR_OK ||\n"
        "\t\tvalue != 0x21000108u) return 6;\n"
        "\tif (OD_get_u32(OD_ENTRY_H1A00, 2, &value, true) != ODR_OK ||\n"
        "\t\tvalue != 0x21000220u) return 7;\n"
        "\tif (OD_get_u8(OD_ENTRY_H2200, 0, &highest, true) != ODR_OK ||\n"
        "\t\thighest != 3u) return 8;\n"
        "\tif (OD_get_u32(OD_ENTRY_H2100, 2, &value, true) != ODR_OK ||\n"
        "\t\tvalue != 0u) return 9;\n"
        "\tif (OD_PERSIST_COMM.x1807_TPDOCommunicationParameter.COB_IDUsedByTPDO !=\n"
        "\t\t0x400u) return 10;\n"
        "\tif (HQ_CONTRACT_ER_MULTI_IO_CANOPEN_ENTITY_OUT1_TPDO_SIZE != 5u) return 11;\n"
        "\tCO_delete(co);\n"
        "\treturn 0;\n"
        "}\n",
        encoding="utf-8",
    )

    includes = [out_dir, driver_dir, CANOPEN_NODE]
    include_args = [argument for path in includes for argument in ("-I", str(path))]
    generated_object = tmp_path / "generated_od.o"
    compiled = subprocess.run(
        [
            _compiler(),
            "-std=c99",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wpedantic",
            *include_args,
            "-c",
            str(out_dir / "OD.c"),
            "-o",
            str(generated_object),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert compiled.returncode == 0, compiled.stderr

    stack_sources = [
        CANOPEN_NODE / "CANopen.c",
        CANOPEN_NODE / "example" / "CO_driver_blank.c",
        CANOPEN_NODE / "301" / "CO_ODinterface.c",
        CANOPEN_NODE / "301" / "CO_NMT_Heartbeat.c",
        CANOPEN_NODE / "301" / "CO_HBconsumer.c",
        CANOPEN_NODE / "301" / "CO_Emergency.c",
        CANOPEN_NODE / "301" / "CO_SDOserver.c",
        CANOPEN_NODE / "301" / "CO_TIME.c",
        CANOPEN_NODE / "301" / "CO_SYNC.c",
        CANOPEN_NODE / "301" / "CO_PDO.c",
        CANOPEN_NODE / "301" / "CO_fifo.c",
        CANOPEN_NODE / "301" / "crc16-ccitt.c",
    ]
    binary = tmp_path / "od_test"
    linked = subprocess.run(
        [
            _compiler(),
            "-std=c99",
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            *include_args,
            *(str(path) for path in stack_sources),
            str(source),
            str(generated_object),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert linked.returncode == 0, linked.stderr
    result = subprocess.run([str(binary)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stderr


# --------------------------------------------------------------------------
# Gateway decode table generation
# --------------------------------------------------------------------------

def _gateway_arguments(output: Path, *devices: Path) -> list[str]:
    arguments = [str(path) for path in devices]
    arguments.extend(["--gateway-table", str(output)])
    return arguments


def test_gateway_table_cli_generates_multiple_device_layouts(tmp_path):
    output = tmp_path / "generated" / "hq_can_gateway_table.h"
    multi_path = DEVICES_DIR / "er_multi_io.yaml"
    rfid_path = DEVICES_DIR / "er_rfid_node.yaml"

    assert generate.main(_gateway_arguments(output, multi_path, rfid_path)) == 0
    source = output.read_text(encoding="utf-8")
    multi = contract.load_device(multi_path)
    rfid = contract.load_device(rfid_path)
    multi_mapping = canopen_map.map_device(multi)
    rfid_mapping = canopen_map.map_device(rfid)

    assert "#include \"hq_can_gateway.h\"" in source
    assert "#define HQ_CAN_GATEWAY_TABLE_COUNT 2u" in source
    assert f".product_code = 0x{multi_mapping.product_code:08X}u" in source
    assert f".product_code = 0x{rfid_mapping.product_code:08X}u" in source
    assert f".revision = 0x{multi_mapping.revision_number:08X}u" in source
    assert f".revision = 0x{rfid_mapping.revision_number:08X}u" in source
    assert '.device_type = "er_multi_io"' in source
    assert '.device_type = "er_rfid_node"' in source
    assert f".meta_entities_json = {json.dumps(cheader.meta_entities_json(multi))}," in source
    assert f".meta_entities_json = {json.dumps(cheader.meta_entities_json(rfid))}," in source
    assert '.entity = "out1"' in source
    assert '.field = "on"' in source
    assert '.field = "level"' in source
    assert ".type = HQ_CAN_GATEWAY_VALUE_BOOL" in source
    assert ".type = HQ_CAN_GATEWAY_VALUE_UINT" in source
    assert ".offset = 1u" in source
    assert ".size = 4u" in source
    assert ".sdo_index = 0x2100u" in source
    assert ".sdo_subindex = 1u" in source
    assert ".sdo_subindex = 2u" in source
    assert ".cob_id_base = 0x500u" in source
    assert '.wire_name = "out1.set"' in source
    assert ".index = 0x2200u" in source
    assert ".param_count = 2u" in source
    assert '.name = "on"' in source
    assert ".subindex = 2u" in source
    assert ".required = true" in source
    assert '.wire_name = "out1.invert"' in source
    assert ".index = 0x2300u" in source
    assert ".field = {" in source
    assert '.name = "failsafe"' in source
    assert ".enum_value_count = 3u" in source
    assert '.field = "uid"' in source
    assert ".type = HQ_CAN_GATEWAY_VALUE_HEX" in source
    assert ".size = 8u" in source
    assert ".entity_index = " in source
    assert ".event_fifo_cob_id_base = 0x" in source
    assert ".index = 0x2400u" not in source
    assert '.entity = "rfid"' in source
    assert '.name = "tag_detected"' in source
    assert '.name = "tag_removed"' in source
    assert ".code = 1u" in source
    assert ".code = 2u" in source
    assert ".event_count = 2u" in source
    assert source == gateway_table.render_gateway_table([multi, rfid])


def test_gateway_table_preserves_enum_domains(tmp_path):
    output = tmp_path / "hq_can_gateway_table.h"

    assert generate.main(_gateway_arguments(output, DEVICES_DIR / "puzzle_rfid.yaml")) == 0
    source = output.read_text(encoding="utf-8")

    assert ".type = HQ_CAN_GATEWAY_VALUE_ENUM" in source
    assert "static const char *const" in source
    assert '"gm_override"' in source


def test_gateway_table_rejects_duplicate_product_codes_without_output(tmp_path, capsys):
    output = tmp_path / "hq_can_gateway_table.h"
    device = DEVICES_DIR / "er_multi_io.yaml"

    assert generate.main(_gateway_arguments(output, device, device)) == 1
    assert "duplicate product code" in capsys.readouterr().err
    assert not output.exists()
    assert generate.main(["--gateway-table", str(output)]) == 2
    assert not output.exists()


def test_gateway_table_and_decoder_compile_and_run_as_c99(tmp_path):
    output = tmp_path / "hq_can_gateway_table.h"
    assert (
        generate.main(
            _gateway_arguments(
                output,
                DEVICES_DIR / "er_multi_io.yaml",
                DEVICES_DIR / "er_rfid_node.yaml",
            )
        )
        == 0
    )
    gateway_dir = REPO_ROOT / "src" / "integrations" / "hq_can_gateway"
    unity_dir = REPO_ROOT / "tests" / "unity" / "src"
    binary = tmp_path / "er_gateway_decode_test"
    compiled = subprocess.run(
        [
            _compiler(),
            "-std=c99",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wpedantic",
            "-I",
            str(tmp_path),
            "-I",
            str(gateway_dir),
            "-I",
            str(unity_dir),
            str(REPO_ROOT / "tests" / "escape_room" / "er_gateway_decode_test.c"),
            str(gateway_dir / "hq_can_gateway.c"),
            str(unity_dir / "unity.c"),
            "-o",
            str(binary),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert compiled.returncode == 0, compiled.stderr
    result = subprocess.run([str(binary)], capture_output=True, text=True, check=False)
    assert result.returncode == 0, result.stdout + result.stderr


# --------------------------------------------------------------------------
# The object dictionary and the gateway table describe one wire layout
# --------------------------------------------------------------------------

def _mapped_contracts() -> list[Path]:
    paths = []
    for path in sorted(DEVICES_DIR.glob("*.yaml")):
        try:
            canopen_map.map_device(contract.load_device(path))
        except contract.ContractError:
            continue  # the contract has no CANopen mapping
        paths.append(path)
    return paths


def _generate_od_and_table(directory: Path, path: Path) -> tuple[str, str, str]:
    directory.mkdir()
    od_dir = directory / "od"
    table = directory / "hq_can_gateway_table.h"
    assert generate.main([str(path), "--canopen-od", str(od_dir)]) == 0
    assert generate.main([str(path), "--gateway-table", str(table)]) == 0
    index = next(od_dir.glob("hq_contract_*_canopen.h"))
    return (
        (od_dir / "OD.c").read_text(encoding="utf-8"),
        index.read_text(encoding="utf-8"),
        table.read_text(encoding="utf-8"),
    )


def _int(text: str) -> int:
    return int(text.rstrip("uU"), 0)


def _od_blocks(od_source: str, first_byte: int) -> dict[int, dict[int, int]]:
    """Return ``{index: {subindex: data length}}`` for the 0x<first_byte>nn objects."""

    blocks: dict[int, dict[int, int]] = {}
    pattern = re.compile(
        rf"\.o_({first_byte:02x}[0-9a-f]{{2}})_\w+ = \{{\n(.*?)\n    \}},",
        re.DOTALL | re.IGNORECASE,
    )
    for match in pattern.finditer(od_source):
        blocks[int(match.group(1), 16)] = {
            int(sub): int(length)
            for sub, length in re.findall(
                r"\.subIndex = (\d+),.*?\.dataLength = (\d+)", match.group(2), re.DOTALL
            )
        }
    return blocks


def _od_tpdos(od_source: str) -> dict[int, tuple[int, list[tuple[int, int, int]]]]:
    """Return ``{TPDO number: (COB-ID base, [(index, subindex, bits)])}``."""

    tpdos = {}
    for match in re.finditer(
        r"\.x(18[0-9A-F]{2})_TPDOCommunicationParameter = \{.*?"
        r"\.COB_IDUsedByTPDO = (0x[0-9A-Fa-f]+)u",
        od_source,
        re.DOTALL,
    ):
        number = int(match.group(1), 16) - 0x1800 + 1
        mapping = re.search(
            rf"\.x1A{number - 1:02X}_TPDOMappingParameter = \{{(.*?)\n    \}},",
            od_source,
            re.DOTALL,
        )
        assert mapping is not None, f"no mapping object for TPDO{number}"
        mapped = []
        for word in re.findall(r"\.applicationObject\d+ = (0x[0-9A-Fa-f]+)u", mapping.group(1)):
            value = int(word, 16)
            if value:
                mapped.append((value >> 16, (value >> 8) & 0xFF, value & 0xFF))
        # CANopenNode adds the node ID at run time, so only the base is compared.
        tpdos[number] = (int(match.group(2), 16) & ~0x7F, mapped)
    return tpdos


def _gateway_rows(text: str) -> list[dict[str, str]]:
    rows = []
    for body in re.findall(r"\n\t\{\n(.*?)\n\t\},", text, re.DOTALL):
        rows.append(dict(re.findall(r"\.(\w+) = ([^,\n]+),", body)))
    return rows


def _gateway_array(table: str, name: str) -> str:
    match = re.search(rf"{re.escape(name)}\[\] = \{{\n(.*?)\n\}};", table, re.DOTALL)
    assert match is not None, f"{name} is missing from the gateway table"
    return "\n" + match.group(1)


def _unquote(value: str) -> str:
    return json.loads(value)


def _implicit_command_errors(od_source, constants, prefix, table, rows) -> list[str]:
    """``game`` and ``reset`` are device objects with one value at subindex 1."""

    errors: list[str] = []
    expected = {"game": ("GAME_ACTIVE", 1), "reset": ("RESET", 0)}
    if set(rows) != set(expected):
        return [f"implicit commands of the gateway table are {sorted(rows)}"]
    blocks = _od_blocks(od_source, 0x20)
    for wire, (position, row) in rows.items():
        name, param_count = expected[wire]
        index = _int(row["index"])
        if constants.get(f"{prefix}_{name}_INDEX") != index:
            errors.append(f"command {wire}: index header disagrees with the gateway")
        if blocks.get(index, {}).get(1) != 1:
            errors.append(f"command {wire}: OD has no one-byte value at subindex 1")
        if _int(row["param_count"]) != param_count:
            errors.append(f"command {wire}: {_int(row['param_count'])} gateway parameters")
        elif param_count:
            (param,) = _gateway_rows(
                _gateway_array(table, f"hq_can_gateway_d0_c{position}_params")
            )
            if (_int(param["subindex"]), _int(param["size"])) != (1, 1):
                errors.append(f"command {wire}: parameter disagrees with the OD")
    return errors


def _agreement_errors(od_source: str, index_header: str, table: str) -> list[str]:
    errors: list[str] = []
    constants = {
        name: _int(value)
        for name, value in re.findall(
            r"#define (\w+) (0x[0-9A-Fa-f]+u?|\d+u?)\s*$", index_header, re.MULTILINE
        )
    }
    prefix = next(
        name[: -len("_DEFAULT_NODE_ID")]
        for name in constants
        if name.endswith("_CANOPEN_DEFAULT_NODE_ID")
    )

    od_tpdos = _od_tpdos(od_source)
    fifo_cob = _int(
        re.search(r"\.event_fifo_cob_id_base = (0x[0-9A-F]+u)", table).group(1)
    )
    if fifo_cob:
        # The TPDO of the event FIFO is the last one and not in the TPDO table.
        fifo = od_tpdos.pop(max(od_tpdos))
        if fifo != (fifo_cob, [(0x2004, 7, 32), (0x2004, 8, 16)]):
            errors.append(f"event FIFO TPDO: OD {fifo} gateway COB-ID 0x{fifo_cob:X}")
        if constants.get(f"{prefix}_EVENT_FIFO_TPDO_COB_ID_BASE") != fifo_cob:
            errors.append("event FIFO COB-ID: index header disagrees with the gateway")
    gateway_tpdos = {}
    for match in re.finditer(
        r"hq_can_gateway_d0_t(\d+)_tpdo = \{\s*\.number = (\d+)u,\s*"
        r"\.cob_id_base = (0x[0-9A-F]+)u,\s*\.size = (\d+)u,",
        table,
    ):
        gateway_tpdos[int(match.group(2))] = (
            int(match.group(1)),
            _int(match.group(3)),
            _int(match.group(4)),
        )
    if set(od_tpdos) != set(gateway_tpdos):
        errors.append(f"TPDO numbers differ: OD {sorted(od_tpdos)} gateway {sorted(gateway_tpdos)}")
    for number, (position, cob_base, size) in sorted(gateway_tpdos.items()):
        if number not in od_tpdos:
            continue
        od_cob, od_mapped = od_tpdos[number]
        if od_cob != cob_base:
            errors.append(f"TPDO{number} COB-ID base: OD 0x{od_cob:X} gateway 0x{cob_base:X}")
        fields = _gateway_rows(_gateway_array(table, f"hq_can_gateway_d0_t{position}_fields"))
        gateway_mapped = [
            (_int(row["sdo_index"]), _int(row["sdo_subindex"]), _int(row["size"]) * 8)
            for row in fields
        ]
        if od_mapped != gateway_mapped:
            errors.append(f"TPDO{number} mapped objects: OD {od_mapped} gateway {gateway_mapped}")
        offset = 0
        for row, (_, _, bits) in zip(fields, od_mapped):
            if _int(row["offset"]) != offset:
                errors.append(
                    f"TPDO{number} {_unquote(row['field'])} offset: "
                    f"OD packing {offset} gateway {_int(row['offset'])}"
                )
            name = (
                f"{prefix}_ENTITY_{_unquote(row['entity']).upper()}_TPDO_"
                f"{_unquote(row['field']).upper()}"
            )
            if constants.get(f"{name}_OFFSET") != _int(row["offset"]):
                errors.append(f"TPDO{number} {name}_OFFSET differs from the gateway")
            if constants.get(f"{name}_SIZE") != _int(row["size"]):
                errors.append(f"TPDO{number} {name}_SIZE differs from the gateway")
            offset += bits // 8
        if offset != size:
            errors.append(f"TPDO{number} size: OD packing {offset} gateway {size}")

    od_commands = _od_blocks(od_source, 0x22)
    gateway_commands = {}
    implicit_commands = {}
    if "hq_can_gateway_d0_commands[]" in table:
        rows = _gateway_rows(_gateway_array(table, "hq_can_gateway_d0_commands"))
        for position, row in enumerate(rows):
            if _int(row["index"]) >> 8 == 0x20:
                implicit_commands[_unquote(row["wire_name"])] = (position, row)
            else:
                gateway_commands[_int(row["index"])] = (position, row)
    errors.extend(
        _implicit_command_errors(od_source, constants, prefix, table, implicit_commands)
    )
    if set(od_commands) != set(gateway_commands):
        errors.append("command objects differ between the OD and the gateway")
    for index, (position, row) in sorted(gateway_commands.items()):
        subs = od_commands.get(index)
        if subs is None:
            continue
        wire = _unquote(row["wire_name"])
        header_name = f"{prefix}_COMMAND_{wire.replace('.', '_').upper()}_INDEX"
        if constants.get(header_name) != index:
            errors.append(f"command {wire}: index header disagrees with the gateway")
        if subs.get(1) != 1:
            errors.append(f"command {wire}: OD has no one-byte trigger at subindex 1")
        params = []
        if _int(row["param_count"]):
            params = _gateway_rows(
                _gateway_array(table, f"hq_can_gateway_d0_c{position}_params")
            )
        if len(subs) != 2 + len(params):
            errors.append(
                f"command {wire}: {len(subs) - 2} OD parameters, {len(params)} in the gateway"
            )
        for param in params:
            sub = _int(param["subindex"])
            if subs.get(sub) != _int(param["size"]):
                errors.append(
                    f"command {wire}.{_unquote(param['name'])}: OD size {subs.get(sub)} "
                    f"gateway size {_int(param['size'])} at subindex {sub}"
                )

    od_parameters = _od_blocks(od_source, 0x23)
    gateway_parameters = {}
    if "hq_can_gateway_d0_parameters[]" in table:
        body = _gateway_array(table, "hq_can_gateway_d0_parameters")
        for match in re.finditer(
            r"\.wire_name = (\"[^\"]+\"),\s*\.index = (0x[0-9A-F]+)u,.*?"
            r"\.size = (\d+)u,\s*\.subindex = (\d+)u,",
            body,
            re.DOTALL,
        ):
            gateway_parameters[_int(match.group(2))] = (
                _unquote(match.group(1)),
                _int(match.group(3)),
                _int(match.group(4)),
            )
    if set(od_parameters) != set(gateway_parameters):
        errors.append("parameter objects differ between the OD and the gateway")
    for index, (wire, size, sub) in sorted(gateway_parameters.items()):
        subs = od_parameters.get(index, {})
        if subs.get(sub) != size:
            errors.append(f"parameter {wire}: OD size {subs.get(sub)} gateway size {size}")
        header_name = f"{prefix}_PARAMETER_{wire.replace('.', '_').upper()}_INDEX"
        if constants.get(header_name) != index:
            errors.append(f"parameter {wire}: index header disagrees with the gateway")
    return errors


def test_the_object_dictionary_and_the_gateway_table_agree(tmp_path):
    paths = _mapped_contracts()
    assert len(paths) >= 3
    for path in paths:
        od_source, index_header, table = _generate_od_and_table(tmp_path / path.stem, path)
        assert _agreement_errors(od_source, index_header, table) == [], path.name


def _gateway_view(mutate):
    """``canopen_map`` as the gateway generator sees it, with ``mutate`` applied."""

    def map_device(device):
        return mutate(canopen_map.map_device(device))

    view = {name: getattr(canopen_map, name) for name in dir(canopen_map)}
    view["map_device"] = map_device
    return SimpleNamespace(**view)


def _change_tpdo(mapping, **changes):
    first = dataclasses.replace(mapping.tpdos[0], **changes)
    return dataclasses.replace(mapping, tpdos=(first, *mapping.tpdos[1:]))


def _shift_first_tpdo_cob_id(mapping):
    return _change_tpdo(mapping, cob_id=mapping.tpdos[0].cob_id + 0x80)


def _shift_second_entry_offset(mapping):
    entries = list(mapping.tpdos[0].entries)
    entries[1] = dataclasses.replace(entries[1], offset=entries[1].offset + 1)
    return _change_tpdo(mapping, entries=tuple(entries))


def _shift_command_subindex(mapping):
    objects = list(mapping.objects)
    for position, obj in enumerate(objects):
        if obj.kind == "command" and obj.member != "trigger":
            objects[position] = dataclasses.replace(obj, subindex=obj.subindex + 1)
            break
    return dataclasses.replace(mapping, objects=tuple(objects))


def _resize_parameter(mapping):
    objects = list(mapping.objects)
    for position, obj in enumerate(objects):
        if obj.kind == "parameter":
            objects[position] = dataclasses.replace(obj, size=(obj.size or 0) + 1)
            break
    return dataclasses.replace(mapping, objects=tuple(objects))


@pytest.mark.parametrize(
    "mutate",
    [
        _shift_first_tpdo_cob_id,
        _shift_second_entry_offset,
        _shift_command_subindex,
        _resize_parameter,
    ],
)
def test_a_changed_mapping_in_one_generator_is_detected(tmp_path, monkeypatch, mutate):
    path = DEVICES_DIR / "er_multi_io.yaml"
    reference = _generate_od_and_table(tmp_path / "reference", path)
    assert _agreement_errors(*reference) == []

    monkeypatch.setattr(gateway_table, "canopen_map", _gateway_view(mutate))
    changed = _generate_od_and_table(tmp_path / "changed", path)
    assert _agreement_errors(*changed) != []


# --------------------------------------------------------------------------
# String lengths and the entity storage
# --------------------------------------------------------------------------


def test_event_data_string_default_needs_no_max_length(tmp_path):
    """Event data is not stored, so the stored string limit does not apply."""

    document = base_entity_type()
    document["events"] = [
        {"id": "tag_detected", "data": [{"id": "uid", "type": "string", "default": "x" * 64}]}
    ]
    parsed = entity_type.load_entity_type(write_entity_type(tmp_path, document))

    assert parsed.events[0].data[0].default == "x" * 64
    assert parsed.events[0].data[0].max_length is None


@pytest.mark.parametrize("value", [float("nan"), float("inf"), float("-inf"), 1e39])
@pytest.mark.parametrize("member", ["default", "min", "max"])
def test_non_finite_float_literals_are_rejected(tmp_path, member, value):
    document = base_device()
    document["parameters"].append({"id": "gain", "type": "float", member: value})
    assert "not a finite number" in invalid(document, tmp_path)


def test_string_max_length_is_emitted_and_sizes_the_storage(tmp_path):
    document = base_device()
    document["parameters"] += [
        {"id": "title", "type": "string"},
        {"id": "note", "type": "string", "max_length": 40, "default": "x" * 40},
    ]
    entity_dir = write_entities(tmp_path, base_entity_type())
    path = write_device(tmp_path, document)
    device = contract.load_device(path, entities_dirs=[entity_dir])
    header = cheader.render_device_header(device, asyncapi.load_mqtt_contract(MQTT_CONTRACT))

    stored = [field for entity in device.entities for field in entity.state]
    stored += list(device.parameters)
    stored += [field for entity in device.entities for field in entity.parameters]
    string_bytes = sum(
        (field.max_length or 32) + 1 for field in stored if field.type == "string"
    )
    assert "\t\t.max_length = 32u,\n" in header
    assert "\t\t.max_length = 40u,\n" in header
    assert f"#define HQ_CONTRACT_DEMO_DEVICE_STRING_BYTES {string_bytes}u\n" in header
    assert (
        f"\t({len(stored)}u + HQ_ENTITY_STRING_SLOTS(HQ_CONTRACT_DEMO_DEVICE_STRING_BYTES))\n"
        in header
    )


@pytest.mark.parametrize(
    "parameter, expected",
    [
        ({"id": "title", "type": "uint", "max_length": 4}, "max_length"),
        ({"id": "title", "type": "string", "max_length": 256}, "max_length"),
        ({"id": "title", "type": "string", "default": "x" * 33}, "set max_length"),
        (
            {"id": "title", "type": "string", "max_length": 3, "default": "four"},
            "longer than max_length 3",
        ),
    ],
)
def test_invalid_string_lengths_are_rejected(tmp_path, parameter, expected):
    document = base_device()
    document["parameters"].append(parameter)
    assert expected in invalid(document, tmp_path)
