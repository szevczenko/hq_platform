# tools/codegen

Generates C headers from the contracts in `contracts/`. The format of the
contracts and the full reference of the generated symbols are documented in
[`docs/CONTRACTS.md`](../../docs/CONTRACTS.md).

## Modules

| Module | Responsibility |
| --- | --- |
| `contract.py` | Device descriptor: YAML loading, JSON Schema validation, semantic checks, in-memory model |
| `entity_type.py` | Entity type descriptor: loading, validation, in-memory model |
| `asyncapi.py` | MQTT contract: AsyncAPI 3 structure validation, topic extraction (QoS, retention, deprecation) |
| `cheader.py` | Rendering of `hq_mqtt_topics.h` and `hq_contract_<id>.h` |
| `generate.py` | CLI: contracts -> headers in a build directory |
| `validate.py` | CLI: validate every contract, write nothing (CI gate) |

The modules are plain modules, not a package: `generate.py` and `validate.py`
run as scripts and import their siblings from the script directory.

## Usage

```bash
# generate the header of one device (the documented invocation)
python tools/codegen/generate.py contracts/devices/puzzle_rfid.yaml --out build/gen

# generate every device at once (the topic header is written once)
python tools/codegen/generate.py contracts/devices/*.yaml --out build/gen

# validate only, no output - the CI schema gate
python tools/codegen/validate.py
```

Generated files always go to a build directory; they are never committed.
In the CMake build the generation is a build-time rule of the target that
consumes the header (`cmake/codegen.cmake`, example `contract_demo`).

## Dependencies

`pyyaml` (contract documents) and `jsonschema` (device schema validation), both
declared in `pyproject.toml`. The build fails at configure time when the
tooling interpreter cannot import them.

## Tests

```bash
python -m pytest tests/tools -q
```

`tests/tools/test_codegen.py` covers the valid contracts of the repository and
one failing case per documented rule, and compiles the generated header in
`examples/common/contract_demo.c`.
