# Device-info documents

`hq_device_info` reads two product-owned JSON documents from paths supplied by
the caller; the service itself has no mount policy. Both documents are strict:
unknown members, duplicate members, non-printable values and an unsupported
`schema_version` are rejected.

## `device.json` — schema version 2

| Member | Type | Constraint |
| --- | --- | --- |
| `schema_version` | number | must be exactly `2` (`HQ_DEVICE_INFO_SCHEMA_VERSION`) |
| `product` | string | 1..32 printable ASCII characters |
| `hardware_revision` | string | 1..16 printable ASCII characters |
| `serial` | string | 1..32 printable ASCII characters |
| `integration_id` | string | 1..64 printable ASCII characters |

`integration_id` is the device identifier inside the integration selected by
the configuration (`HQ_INTEGRATION_*`). It is integration-neutral: the
ThingsBoard integration uses it as the device name, a later Home Assistant or
Node-RED integration uses it as its own identifier.

Template: `examples/common/device_info.template.json`.

### Schema history

| Version | Change |
| --- | --- |
| 1 | Contained the ThingsBoard-specific device name member. |
| 2 | Replaced that member with `integration_id`. |

There is no data migration: no product uses schema version 1. A version 1
file is rejected by `hq_device_info_load()` with
`HQ_JSON_DOC_ERR_UNSUPPORTED`, so an old file fails loudly instead of being
silently reinterpreted.

## `manufacturing.json` — schema version 1

| Member | Type | Constraint |
| --- | --- | --- |
| `schema_version` | number | must be exactly `1` (`HQ_DEVICE_MANUFACTURING_SCHEMA_VERSION`) |
| `manufacturing_state` | number | `0` unprovisioned, `1` provisioned, `2` quarantined |
| `credential_mode` | number | `0` none, `1` PSK, `2` mTLS |

Template: `examples/common/manufacturing.template.json`.

## Error codes

| Status | Meaning |
| --- | --- |
| `HQ_JSON_DOC_OK` | document accepted and loaded |
| `HQ_JSON_DOC_ERR_ARGUMENT` | null path or output pointer |
| `HQ_JSON_DOC_ERR_IO` / `HQ_JSON_DOC_ERR_NOT_FOUND` | file cannot be read |
| `HQ_JSON_DOC_ERR_BOUNDS` | document exceeds `HQ_DEVICE_INFO_MAX_FILE_BYTES` |
| `HQ_JSON_DOC_ERR_MALFORMED` | invalid JSON, unknown/duplicate member, missing member, or invalid value |
| `HQ_JSON_DOC_ERR_UNSUPPORTED` | integral `schema_version` other than the one this implementation supports |
