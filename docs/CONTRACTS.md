# Contracts and code generation

Status: implemented (`contracts/`, `tools/codegen/`). `contracts/` is the source of
truth for the topic namespace and the device contracts. History: stage M4 of
`docs/archive/MIGRATION_PLAN.md`.

## 1. Why contracts

The firmware, the escape-room gateway, the screen controller and the
broker-facing integrations must agree on names: entity identifiers, state field
names, command names, topic templates. Writing those names twice - once in a
document and once in C - guarantees that they diverge.

`contracts/` is therefore the single source of truth and `tools/codegen/`
generates the C side from it:

```text
contracts/entities/<type>.yaml  entity type: state fields, events, integration
        |
        +--> tools/codegen/generate.py -----+
contracts/devices/<id>.yaml    device model (entity instances, commands,
        |                       parameters)
        +--> tools/codegen/generate.py --> build/gen/hq_contract_<id>.h
contracts/mqtt.asyncapi.yaml     topic and payload contract
        |
        +--> tools/codegen/generate.py --> build/gen/hq_mqtt_topics.h
```

Rules that follow from this:

* **Generated files are never committed.** They are written to the build
  directory (`build/gen` in the CMake build, `HQ_CODEGEN_OUT_DIR`). A generated
  file in the tree is a file that can be edited by hand.
* **A contract that does not validate is not generated.** Validation runs
  before anything is written, so an invalid document produces no output at all.
* **The contract is versioned, not the generated header.** A breaking change of
  the format bumps `schema_version` of the documents; there is no
  compatibility layer (the project has no products and no releases).

## 2. Directory layout

```text
contracts/
├─ devices/
│  ├─ schema.json          JSON Schema (2020-12) of a device descriptor
│  ├─ puzzle_rfid.yaml     escape-room RFID puzzle node
│  └─ rgb_lamp.yaml        smart-home RGB lamp
├─ entities/
│  ├─ schema.json          JSON Schema (2020-12) of an entity type descriptor
│  ├─ input.yaml           escape-room entity types
│  ├─ output.yaml
│  ├─ rfid_reader.yaml
│  ├─ puzzle.yaml
│  └─ rgb_light.yaml       smart-home entity type of the RGB lamp
└─ mqtt.asyncapi.yaml      AsyncAPI 3.0 topic and payload contract

tools/codegen/
├─ contract.py             device descriptor: loading, validation, model
├─ entity_type.py          entity type descriptor: loading, validation, model
├─ asyncapi.py             MQTT contract: loading, validation, topics
├─ cheader.py             C header rendering
├─ generate.py             CLI: contracts -> headers
├─ validate.py             CLI: validate everything (CI gate)
└─ README.md               short usage reference

tests/tools/test_codegen.py   pytest suite (valid and invalid documents)
examples/common/contract_demo.c   consumer of a generated header
cmake/codegen.cmake               build-time generation helper
```

The CANopen object-dictionary mapping of the same entities, commands and
parameters is added later by the CAN backlog (ARCH-12), which extends
the device schema with a `canopen` section and the generator with the
object-dictionary sources. It is deliberately not part of the format yet.

## 3. Device contract

One file per device: `contracts/devices/<id>.yaml`. The file name **must** equal
`device.id`; the generator rejects a mismatch because the identifier is the
prefix of every generated C symbol. A device descriptor is version 2 of the
format: it lists entity *instances* that reference the entity types of
`contracts/entities/` (or of an extra entity directory), plus the device-wide
commands and parameters. Inline entity definitions (a `kind`, `state` or
`events` member of an entity) belonged to version 1 and are rejected.

```yaml
schema_version: 2

device:
  id: puzzle_rfid            # identifier, equals the file name
  name: RFID puzzle node     # human readable name
  description: ...           # optional, one sentence
  profile: puzzle_node       # optional, defconfig/<profile>.defconfig

entities: [...]              # at least one entity instance
commands: [...]
parameters: [...]
```

### 3.1 Entities

An entity is one addressable part of the device model. A device lists its
entity instances; each instance is `{id, name, type}`, where `type` names an
entity type document (`contracts/entities/<type>.yaml` or a file of the same
name in an entity directory passed to the tools). The type, not the device
model, defines the state fields, the events, the presentation kind and the
Home Assistant integration of the entity (ESCAPE_ROOM_POC §4.1).

```yaml
entities:
  - id: puzzle
    name: RFID puzzle
    type: puzzle            # contracts/entities/puzzle.yaml
  - id: lock
    name: Lock
    type: output            # contracts/entities/output.yaml
```

An entity type document defines the reusable half:

```yaml
schema_version: 1           # entity type format (contracts/entities/schema.json)

type:
  id: output                # identifier, equals the file name
  name: Output
  kind: actuator            # puzzle | lock | sensor | actuator | screen | controller
  description: Generic on/off output with an optional PWM level.

state:                      # named state fields, in document order
  - id: "on"
    type: bool
events: []
commands: [...]
parameters: [...]
integration: ...            # optional, see 3.1.1
```

The instance carries the `id` and the `name`; everything else (the kind, the
description, the state fields, the events, the integration) comes from the
referenced type. Entity types are validated by `tools/codegen/entity_type.py`
against `contracts/entities/schema.json`.

### 3.1.1 Integration entities

The same contract feeds the entity table of `hq_integration_config_t::entities`
(ARCH-20/21). Define `HQ_CONTRACT_INTEGRATION_ENTITIES` before including the
generated header and pass `hq_contract_<id>_integration_entities` and
`HQ_CONTRACT_<ID>_INTEGRATION_ENTITY_COUNT` to the integration. State paths are
`<entity>.<state field>` in the state document the product publishes.

* An entity whose type has an `integration` block (`component: light`,
  `power` = a bool state field, `power_command`, optionally `level` = a `uint`
  state field with `max` and `level_command`) becomes ONE dimmable light; its
  other state fields are not exposed. The block is part of the entity type
  document; the commands it names are checked against the commands of the
  device that references the type.
* Every other entity gives one sensor per numeric, string or enum state field
  (`<entity>_<field>`, at most 32 characters; at most 8 entities in all).
  Bool fields have no sensor form and are skipped.
* The adapter sends `{"payload":"ON"|"OFF"}` (or `{"on":bool}`) on the power
  command and `{"brightness":N}` on the level command; a handler validating
  against the contract must accept the former (the level command must declare a
  `brightness` parameter, checked by the generator).
* A table the generator cannot build (id over 32 characters, more than 8
  entities, duplicate ids or commands, path over 48 characters, a path segment
  named like a dict method such as `values`) produces `#error` only when
  `HQ_CONTRACT_INTEGRATION_ENTITIES` is defined; other consumers of the header
  are unaffected.
* Colour is not part of the contract mapping yet (a `#rrggbb` string is not the
  `[r,g,b]` array the light colour needs).

The generator writes into the build directory and accepts a contract anywhere
on disk, so a product keeps its contract in its own repository.

### 3.2 Commands

A command is published on `hq/v1/<site_id>/<device_id>/cmd/<name>`; its
parameters are the members of the `params` object of the command payload. A
command declared by an entity type belongs to each instance of that type and
its wire name is `<entity>.<command>`. A command declared by the device keeps
the plain identifier. No wire name may be longer than 48 characters
(`HQ_INTEGRATION_COMMAND_NAME_MAX_LEN`).

Every device implicitly has the device-level command `configure` with the
parameters `entity` (string, optional), `id` (string, required) and `value`
(string, required); the application uses it to write a configuration parameter.
A contract that declares its own `configure` is rejected.

```yaml
commands:
  - id: solve
    description: Solve the puzzle on behalf of the game controller.
    params:
      - id: reason
        type: enum
        values: [player, gm_override, timeout, failsafe]
        default: gm_override
        required: true
```

### 3.3 Parameters

Configuration parameters of the device or of an entity type (timeouts, limits,
installed hardware). An entity type parameter belongs to each entity instance.
They are validated by the application against the contract - the generated
header carries the default value and the allowed range.

```yaml
parameters:
  - id: timeout_ms
    type: uint
    unit: ms
    default: 60000
    min: 1000
    max: 600000
    description: Time from heartbeat loss to the fail-safe unlock request.
```

### 3.4 Value fields

State fields, command parameters and configuration parameters share one
definition:

| Member | Required | Meaning |
| --- | --- | --- |
| `id` | yes | Identifier: `[a-z][a-z0-9_]*`, unique per entity / command / document |
| `type` | yes | `bool`, `uint`, `int`, `float`, `string` or `enum` |
| `description` | no | One sentence, copied into the metadata skeleton |
| `unit` | no | Unit of a numeric value (`ms`, `percent`, ...) |
| `values` | enum only | Allowed values, in declaration order; required for `enum`, forbidden otherwise |
| `default` | no | Default value; its type must match `type` and it must lie inside `min`/`max` |
| `min`, `max` | no | Inclusive range of a numeric value; forbidden for `bool`, `string` and `enum` |
| `required` | command parameters only | The parameter must be present in the command payload |

### 3.5 Validation rules

`tools/codegen/contract.py` enforces, in this order:

1. the document is valid YAML and not empty;
2. `schema_version` is 2 - a version 1 document (inline entity definitions)
   fails with a message that names its version;
3. the document matches `contracts/devices/schema.json` (shape, required
   members, value domains, unknown members rejected - a new section such as
   `canopen` must be added to the schema first);
4. every entity `type` resolves to a type document: the `--entities-dir`
   directories, the `entities/` directory of the device's contract tree and
   the repository `contracts/entities/` are searched in this order;
5. the semantic rules the schema cannot express:
   * `device.id` equals the file name;
   * entity, command and parameter identifiers are unique in their scope, the
     scoped command wire name is at most 48 characters and the device does not
     declare its own `configure`;
   * the `integration` block of a referenced type fits the state fields of
     that type and the commands of the device;
   * a `default` matches the declared type and lies inside `min`/`max`;
   * `min` is not greater than `max`;
   * `values` holds no duplicates;
   * `required` is only used on command parameters.

All findings of a document are reported in one error, not only the first one.

## 4. MQTT contract

`contracts/mqtt.asyncapi.yaml` is an AsyncAPI 3.0 document. It describes the
topic namespace of `03-protokoly-i-kontrakty.md` section 5 and the JSON payloads
of the messages.

### 4.1 Channels

Every channel has an `address` (the topic template), the `parameters` the
address uses, a `messages` mapping and two hq extensions:

| Extension | Meaning |
| --- | --- |
| `x-hq-qos` | QoS of the channel: `0`, `1` or `2` |
| `x-hq-retained` | `true` when the broker keeps the last message of the channel |

```yaml
channels:
  device_state:
    address: 'hq/v1/{site_id}/{device_id}/state'
    parameters:
      site_id:
        $ref: '#/components/parameters/site_id'
      device_id:
        $ref: '#/components/parameters/device_id'
    x-hq-qos: 1
    x-hq-retained: true
    messages:
      state:
        $ref: '#/components/messages/state'
```

Operations name the direction from the point of view of the platform:
`publish_*` is a message the platform sends, `subscribe_*` a message it
consumes. The screen topics are produced by `screen-ctrl` (a separate project),
so the gateway subscribes to their state, event and availability.

A channel that only survives for an existing consumer carries the standard
AsyncAPI `deprecated: true`; it stays in the generated topic header until the
consumer is gone, and is removed with the next contract version bump.

### 4.2 Topic namespace

| Channel | Address | QoS | Retained |
| --- | --- | --- | --- |
| `device_availability` | `hq/v1/{site_id}/{device_id}/availability` | 1 | yes |
| `device_meta` | `hq/v1/{site_id}/{device_id}/meta` | 1 | yes |
| `device_state` | `hq/v1/{site_id}/{device_id}/state` | 1 | yes |
| `device_event` | `hq/v1/{site_id}/{device_id}/event` | 1 | no |
| `device_command` | `hq/v1/{site_id}/{device_id}/cmd/{name}` | 1 | no |
| `device_command_result` | `hq/v1/{site_id}/{device_id}/cmd/{name}/res` | 1 | no |
| `device_health` | `hq/v1/{site_id}/{device_id}/health` | 0 | no |
| `game_heartbeat` | `hq/v1/{site_id}/{room_id}/gm/heartbeat` | 0 | no |
| `puzzle_state` | `hq/v1/{site_id}/{room_id}/{device_id}/puzzle/{puzzle_id}/state` | 1 | yes |
| `puzzle_event` | `hq/v1/{site_id}/{room_id}/{device_id}/puzzle/{puzzle_id}/event` | 1 | no |
| `puzzle_command` | `hq/v1/{site_id}/{room_id}/{device_id}/puzzle/{puzzle_id}/cmd/{name}` | 1 | no |
| `screen_command` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/cmd/{name}` | 1 | no |
| `screen_state` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/state` | 1 | yes |
| `screen_event` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/event` | 1 | no |
| `screen_availability` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/availability` | 1 | yes |

The eight device and game-controller topics are the **core set of contract v1**:
`tools/codegen/asyncapi.py` (`REQUIRED_ADDRESSES`) fails the validation when one
of them disappears, so a consumer cannot lose a topic silently.

The three `puzzle_*` channels are `deprecated: true`: they are superseded by the
device channels of the child devices behind the gateway (ESCAPE_ROOM_POC §5.2)
and are removed with the next contract version bump.

### 4.3 Payload conventions

Every payload is JSON and carries:

| Member | Meaning |
| --- | --- |
| `v` | Schema version of the payload; `1` in this contract |
| `ts` | Milliseconds since the Unix epoch (`meta` has none: it never changes at run time) |
| `seq`, `event_id` | Event payloads: monotonic sequence number and event identity for de-duplication |
| `command_id`, `corr_id`, `expires_at` | Command payloads: idempotency key, correlation identifier, expiry |
| `corr_id`, `ok`, `code`, `error` | Command results: the correlation identifier of the request and the outcome |

Commands are idempotent (QoS1 may deliver a duplicate), never retained, and a
command that arrives after `expires_at` is rejected. State, meta, availability
and the puzzle/screen state are retained; events and commands are not.

#### 4.3.1 `meta`: identity and entity instances

`meta` (contract version 2.0.0) describes one firmware variant, so it is
constant at run time and has no timestamp:

```json
{
  "v": 1,
  "device_type": "puzzle_rfid",
  "contract_rev": "3f9c1a02",
  "fw_version": "0.4.0",
  "name": "RFID puzzle node",
  "via": "gw-9c4f0a1b2c3d",
  "entities": [{"id": "out1", "type": "output", "name": "Lock"}]
}
```

* `device_type` is the device contract identifier, `contract_rev` the
  `HQ_CONTRACT_<ID>_REV` of the generated header, `fw_version` the firmware
  version;
* `name` and the per-entity `name` are the human readable names of the contract;
* `via` is the gateway that publishes the document on behalf of a child device
  (a CAN node) and is absent when the device talks to the broker itself;
* `entities` lists the entity instances in contract order.

#### 4.3.2 `state`: one document per device

`state` is one retained document per device, because a retained topic holds one
message:

```json
{
  "v": 1,
  "ts": 1766000000000,
  "failsafe": false,
  "entities": {"out1": {"on": true}, "in1": {"closed": false}},
  "params": {"out1.failsafe": "off"}
}
```

* `failsafe` is true while the device is in its fail-safe state after the loss
  of the game controller; a reset clears it;
* `entities` maps every entity instance identifier of the contract to the named
  state fields of that instance;
* `params`, when present, carries the configuration parameters, keyed by
  `<entity>.<parameter>` for an entity parameter and by the plain identifier for
  a device parameter.

#### 4.3.3 Command names

A command of an entity instance is addressed as `<entity>.<command>` on
`hq/v1/<site_id>/<device_id>/cmd/<name>` (`out1.set`, `reader.start`); a
device-level command (`configure`, `reboot`, `identify`) keeps the plain
identifier. The result topic carries the same `<name>`.

### 4.3.4 Availability: birth message and broker last will

The availability channel is the one channel with two producers:

| Producer | When | Payload |
| --- | --- | --- |
| the device (birth message) | on every successful (re)connect | `online`, retained, QoS 1 |
| the device (clean shutdown) | `hq_integration_deinit()`, before the MQTT DISCONNECT | `offline`, retained, QoS 1 |
| the broker (last will) | the session ends **without** an MQTT DISCONNECT (power cut, panic, RF loss, keepalive expiry) | `offline`, retained, QoS 1 |

The will is registered by the integration that owns the topic before the
transport starts, through `mqtt_app_set_will()` (`src/connectivity/hq_mqtt/
include/mqtt_app.h`); the Home Assistant adapter registers it for
`hq/v1/<site>/<id>/availability`. A clean shutdown suppresses the will (MQTT
3.1.1 §3.1.2.5) and publishes `offline` itself, so the two paths never
double-publish and a device that restarts cleanly is never reported offline
after it is back. The will is consumer state, not broker configuration: it is
deliberately absent from `mqtt_config` and `mqtt_config_snapshot_t`, so the
verified-TLS gate keeps comparing exactly the transport values it compared
before. Both paths are covered by broker-backed tests
(`mqtt_will_broker_tests`, `hq_homeassistant_will_broker_tests` and
`hq_homeassistant_mtls_broker_tests` in
`scripts/validate_broker_integration_tests.sh`).

### 4.4 Validation rules

`tools/codegen/asyncapi.py` checks:

1. `asyncapi` is a 3.x version string, `info.title` and `info.version` exist;
2. every channel has an address inside `hq/v1/`, a valid `x-hq-qos`, a boolean
   `x-hq-retained` and, when present, a boolean `deprecated`;
3. every placeholder of an address is declared in the channel `parameters`, and
   every declared parameter is used by the address;
4. every `$ref` points at an existing message, parameter, channel or payload
   schema;
5. every channel is used by at least one operation, and every operation has an
   `action` of `send` or `receive`;
6. the core topic set of contract v1 is present.

## 5. Code generation

### 5.1 Command line

```bash
# one device, default MQTT contract (contracts/mqtt.asyncapi.yaml) and the
# entity types of contracts/entities/
python tools/codegen/generate.py contracts/devices/puzzle_rfid.yaml --out build/gen

# several devices at once; the topic header is written once
python tools/codegen/generate.py contracts/devices/*.yaml --out build/gen

# a product contract tree with its own entity types (repeatable option)
python tools/codegen/generate.py product/devices/my_device.yaml --out build/gen \
    --entities-dir product/entities --entities-dir shared/entities

# validate only (no output) - the CI schema gate; --contracts selects a
# contract tree, --entities-dir adds extra entity type directories (repeatable)
python tools/codegen/validate.py
python tools/codegen/validate.py --contracts product/ --entities-dir shared/entities
```

Both tools resolve an entity `type` through the `--entities-dir` directories,
then the `entities/` directory of the device's contract tree
(`contracts/entities/` for the repository), and they exit with status 1 and
print `error: ...` on stderr when a contract is invalid; `generate.py` writes
nothing in that case.

### 5.2 Generated files

`hq_mqtt_topics.h` (from the AsyncAPI contract):

| Symbol | Meaning |
| --- | --- |
| `HQ_MQTT_TOPIC_VERSION`, `HQ_MQTT_TOPIC_PREFIX` | Contract version and the `hq/v1/` namespace |
| `HQ_MQTT_TOPIC_COUNT` | Number of topics |
| `HQ_MQTT_TOPIC_<CHANNEL>` | Topic template of one channel, e.g. `HQ_MQTT_TOPIC_DEVICE_STATE` |
| `hq_mqtt_topic_meta_t`, `hq_mqtt_topic_table()` | Table of name, template, QoS and retention |

`hq_contract_<id>.h` (from one device descriptor, includes the topic header):

| Symbol | Meaning |
| --- | --- |
| `HQ_CONTRACT_<ID>_SCHEMA_VERSION`, `_ID`, `_NAME`, `_DESCRIPTION`, `_PROFILE` | Contract identity |
| `HQ_CONTRACT_<ID>_REV`, `_REV_U32` | Contract revision: 8 hex digits of the SHA-256 over the canonical JSON of the device document and its entity types, as a string and as a 32-bit value |
| `HQ_CONTRACT_<ID>_VALUE_*`, `hq_contract_<id>_value_type_t` | Value types of the format |
| `HQ_CONTRACT_<ID>_KIND_*`, `hq_contract_<id>_entity_kind_t` | Entity kinds |
| `HQ_CONTRACT_<ID>_ENTITY_<ENTITY>`, `hq_contract_<id>_entity_t` | Entity identifiers |
| `HQ_CONTRACT_<ID>_ENTITY_<ENTITY>_{ID,NAME,KIND,STATE_COUNT,EVENT_COUNT}` | Entity constants |
| `HQ_CONTRACT_<ID>_STATE_<ENTITY>_<FIELD>`, `hq_contract_<id>_state_t` | State field identifiers |
| `HQ_CONTRACT_<ID>_STATE_<ENTITY>_<FIELD>_{ID,ENTITY,TYPE,UNIT,VALUES,VALUE_COUNT}` | State field constants |
| `HQ_CONTRACT_<ID>_CMD_<COMMAND>`, `hq_contract_<id>_command_t` | Device-level command identifiers |
| `HQ_CONTRACT_<ID>_CMD_<COMMAND>_{ID,PARAM_COUNT}` | Device-level command constants |
| `HQ_CONTRACT_<ID>_CMD_<ENTITY>_<COMMAND>` | Entity-scoped command identifiers |
| `HQ_CONTRACT_<ID>_CMD_<ENTITY>_<COMMAND>_{ID,PARAM_COUNT}` | Entity-scoped command constants (`_ID` is the wire name `<entity>.<command>`) |
| `HQ_CONTRACT_<ID>_CMD_<COMMAND>_PARAM_<PARAM>_*` | Command parameter constants |
| `HQ_CONTRACT_<ID>_PARAM_<PARAM>`, `hq_contract_<id>_parameter_t` | Device-level parameter identifiers |
| `HQ_CONTRACT_<ID>_PARAM_<PARAM>_{ID,TYPE,UNIT,VALUES,VALUE_COUNT,DEFAULT,MIN,MAX}` | Device-level parameter constants |
| `HQ_CONTRACT_<ID>_PARAM_<ENTITY>_<PARAM>_*` | Entity-scoped parameter constants |
| `hq_contract_<id>_{entity,state,event,command,parameter}_meta_t` | Metadata skeleton |
| `hq_contract_<id>_meta_t`, `hq_contract_<id>_meta()` | Device metadata and its accessor |
| `hq_contract_<id>_value_type_name()` | Printable name of a value type |

The `<ENTITY>`, `<FIELD>`, `<COMMAND>` and `<PARAM>` fragments are the
identifiers of the contract, upper-cased. Enum values are emitted as a
`|`-separated `_VALUES` string plus a `_VALUE_COUNT`; an enum `default` becomes
`_DEFAULT_NAME` (the value) and `_DEFAULT_INDEX` (its position in `values`),
while every other type emits a `_DEFAULT` literal of its C type (`60000u`,
`true`, `"text"`).

Every symbol is prefixed with the contract identifier and the headers are
self-contained C99, so two generated headers can be included by the same
translation unit. The metadata skeleton is what a transport turns into the
`meta` payload and what a configuration loader validates the stored parameters
against; it contains the tables (`entities`, `state`, `events`, `commands`,
`parameters`) and the `static inline` accessor that returns them.

### 5.3 Build integration

`cmake/codegen.cmake` adds the generation rule to a CMake target:

```cmake
include(${HQ_REPO_ROOT}/cmake/codegen.cmake)
hq_codegen_require_python()
hq_codegen_contract_header(
  ${HQ_DEVICE_CONTRACTS_DIR}/puzzle_rfid.yaml
  HQ_CONTRACT_PUZZLE_RFID_HEADER
)

add_executable(contract_demo demo.c ${HQ_CONTRACT_PUZZLE_RFID_HEADER})
target_include_directories(contract_demo PRIVATE ${HQ_CODEGEN_OUT_DIR})
```

* the header is listed as a source of the target, so it is generated before the
  compiler runs and a change of the contract (or of the generator) triggers a
  regeneration;
* `hq_codegen_require_python()` fails at **configure** time when the tooling
  interpreter cannot import `yaml` or `jsonschema`, with the command that fixes
  it - a missing dependency never turns into a build error of an unrelated
  target;
* the output directory is `HQ_CODEGEN_OUT_DIR` (`<build>/gen` by default).

`examples/common/contract_demo.c` is the reference consumer: it includes the
generated header, prints the metadata and seeds `hq_device_info_t` from the
generated identifiers. It is built by the standard POSIX build
(`-DHQ_BUILD_EXAMPLES=ON`) and proves that the generated header compiles.

## 6. Validation in CI

| Gate | Command | Covers |
| --- | --- | --- |
| Contracts job (`build.yml`) | `python3 tools/codegen/validate.py` | every device descriptor and the MQTT contract |
| Contracts job (`build.yml`) | `python3 tools/codegen/generate.py contracts/devices/*.yaml --out build/gen` | the documented generator invocation |
| Unit tests (`tools_tests`) | `pytest tests/tools` | generator and validator behavior, valid and invalid documents |
| POSIX build | `contract_demo` target | the generated header compiles in an example |

The pytest suite (`tests/tools/test_codegen.py`) covers the accepted documents
(the contracts of the repository) and one failing case per documented rule -
schema violations, duplicate identifiers, typed default values, ranges, the
file-name convention, the topic structure - plus the compile-and-run check of
the generated header.

## 7. Extending the format

1. **New member of a device descriptor** (for example the `canopen` section of
   ARCH-12): add it to `contracts/devices/schema.json`, extend
   `tools/codegen/contract.py` (model plus semantic checks) and
   `tools/codegen/cheader.py` (rendering), and add tests. The schema rejects
   unknown members on purpose, so a document cannot carry a section the
   generator ignores.
2. **New topic**: add a channel with `x-hq-qos`, `x-hq-retained`, its
   parameters and messages, add the operation that uses it, and regenerate.
   The topic identifier appears in `hq_mqtt_topics.h` automatically.
3. **New device**: add `contracts/devices/<id>.yaml`; the file name is the
   contract identifier and the generated header name.
4. **Breaking change of a format**: bump `schema_version` (device descriptor)
   or the AsyncAPI `info.version` (topics). There is no migration path: the
   project has no products yet, and a stale document must fail validation
   instead of being silently accepted.
