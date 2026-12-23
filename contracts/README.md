# contracts/

Source of truth for the externally visible model of the platform, version 2 of
the contract formats.

| Path | Content |
| --- | --- |
| `devices/<id>.yaml` | One device: entity instances (each referencing an entity type), device commands and configuration parameters (`schema_version: 2`) |
| `devices/schema.json` | JSON Schema (2020-12) of a device descriptor |
| `entities/<type>.yaml` | One entity type: state fields, events, commands, parameters and the optional Home Assistant integration (`schema_version: 1`) |
| `entities/profiles.yaml` | Presentation profiles (`lock`, `light`, `contact`): labels, command and event aliases, default `failsafe` |
| `entities/schema.json` | JSON Schema (2020-12) of an entity type descriptor |
| `catalog.schema.json` | JSON Schema (2020-12) of the Node-RED catalogue (`generate.py --catalog`) and of `entities/profiles.yaml` |
| `mqtt.asyncapi.yaml` | MQTT topic and payload contract, `hq/v1/<site_id>/...` (AsyncAPI 3.0) |
| `README.md` | This file |

The shipped device contracts are the reference devices of the escape-room POC
(`er_rfid_node.yaml`, `er_multi_io.yaml`, `er_gateway.yaml`) plus the two
earlier examples (`puzzle_rfid.yaml`, `rgb_lamp.yaml`). A product keeps its own
device contracts in its own repository. Pass device paths to `generate.py` (or
`--contracts` to `validate.py`) for the contract tree, and use `--entities-dir`
for entity directories.

Nothing here is compiled directly: `tools/codegen/generate.py` validates these
documents and generates the C headers and the Node-RED catalogue into a build
directory. The format, the validation rules, the generated symbols and the
catalogue are documented in [`docs/CONTRACTS.md`](../docs/CONTRACTS.md).

Validate everything (the CI gate):

```bash
python tools/codegen/validate.py

# a product contract tree with its own entity types
python tools/codegen/validate.py --contracts product/ --entities-dir shared/entities

# generate the catalogue Node-RED loads
python tools/codegen/generate.py --catalog build/gen/catalog.json
```
