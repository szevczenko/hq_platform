# contracts/

Source of truth for the externally visible model of the platform:

| Path | Content |
| --- | --- |
| `devices/<id>.yaml` | One device: entities (state fields, events), commands, configuration parameters |
| `devices/schema.json` | JSON Schema of a device descriptor |
| `mqtt.asyncapi.yaml` | MQTT topic and payload contract, `hq/v1/<site_id>/...` (AsyncAPI 3.0) |

Nothing here is compiled directly: `tools/codegen/generate.py` validates these
documents and generates the C headers into the build directory. The format, the
validation rules and the generated symbols are documented in
[`docs/CONTRACTS.md`](../docs/CONTRACTS.md).

Validate everything (the CI gate):

```bash
python tools/codegen/validate.py
```
