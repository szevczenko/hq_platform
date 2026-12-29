# Contracts and code generation

Status: implemented (`contracts/`, `tools/codegen/`). `contracts/` is the source of
truth for the topic namespace and the device contracts. History: stage M4 of
`docs/archive/MIGRATION_PLAN.md`.

## 1. Why contracts

The firmware, the escape-room gateway, the screen controller and the
broker-facing integrations must agree on names: entity identifiers, entity
types, state field names, command names, topic templates. Writing those names
twice - once in a document and once in C - guarantees that they diverge.

`contracts/` is therefore the single source of truth and `tools/codegen/`
generates the C side and the Node-RED catalogue from it:

```text
contracts/entities/<type>.yaml  entity type: state, events, commands, parameters
contracts/entities/profiles.yaml  presentation profiles (labels, aliases)
        |
        +--> tools/codegen/generate.py --catalog --> <catalog>.json
        |
        +--> tools/codegen/generate.py -----+
contracts/devices/<id>.yaml    device model (entity instances referencing
        |                      entity types, commands, parameters)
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
* **An entity type is defined once.** A device lists entity instances that
  reference a type; the type defines the state fields, events, commands and
  parameters of every instance. The firmware does not know whether an output
  drives a lock or a light: that is a presentation profile in Node-RED
  (`docs/ESCAPE_ROOM_POC.md` §4.1).

## 2. Directory layout

```text
contracts/
├─ catalog.schema.json     JSON Schema (2020-12) of the catalogue and profiles.yaml
├─ devices/
│  ├─ schema.json          JSON Schema (2020-12) of a device descriptor
│  ├─ er_rfid_node.yaml    reference RFID reader node (1 rfid_reader)
│  ├─ er_multi_io.yaml     reference multi I/O node (out1..out4, in1..in4)
│  ├─ er_gateway.yaml      reference gateway (rfid, in1, in2, out1, out2)
│  ├─ puzzle_rfid.yaml     escape-room RFID puzzle node (puzzle, output)
│  └─ rgb_lamp.yaml        smart-home RGB lamp (rgb_light)
├─ entities/
│  ├─ schema.json          JSON Schema (2020-12) of an entity type descriptor
│  ├─ input.yaml           escape-room base entity types
│  ├─ output.yaml
│  ├─ rfid_reader.yaml
│  ├─ puzzle.yaml
│  ├─ rgb_light.yaml       smart-home entity type of the RGB lamp
│  └─ profiles.yaml        presentation profiles lock, light, contact
├─ mqtt.asyncapi.yaml      AsyncAPI 3.0 topic and payload contract
└─ README.md               short path reference

tools/codegen/
├─ contract.py             device descriptor: loading, validation, model, contract_rev
├─ entity_type.py          entity type descriptor: loading, validation, model
├─ catalog.py              profiles and Node-RED catalogue: loading, validation, output
├─ asyncapi.py             MQTT contract: loading, validation, topics
├─ cheader.py              C header rendering
├─ generate.py             CLI: contracts -> headers and catalogue
├─ validate.py             CLI: validate everything (CI gate)
└─ README.md               short usage reference

tests/tools/test_codegen.py       pytest suite (valid and invalid documents)
examples/common/contract_demo.c   consumer of a generated header
cmake/codegen.cmake               build-time generation helper
```

### 2.1 Entity type search path

Both CLIs resolve an entity `type` from a list of entity directories, in this
order:

1. every `--entities-dir DIR` given on the command line (repeatable), in the
   order given;
2. the `entities/` directory of the device's contract tree (`<tree>/entities/`
   for a device in `<tree>/devices/`), so a product tree can override a type or
   add its own;
3. the repository `contracts/entities/` as the fallback.

`generate.py --catalog FILE` collects the entity types and profiles of all of
those directories (the `--entities-dir` directories, the tree directories of
the device contracts on the command line, and `contracts/entities/`) into one
catalogue document. The first definition of a type or profile identifier wins.

The CANopen object-dictionary mapping of the same entities, commands and
parameters is derived by the generator (`docs/CAN.md`); the optional `canopen`
section of a device descriptor (3.7) holds what cannot be derived.

## 3. Device contract (version 2)

One file per device: `contracts/devices/<id>.yaml`. The file name **must** equal
`device.id`; the generator rejects a mismatch because the identifier is the
prefix of every generated C symbol. A device descriptor is version 2 of the
format: it lists entity *instances* that reference the entity types of
`contracts/entities/` (or of an extra entity directory), plus the device-wide
commands and parameters. Inline entity definitions (a `kind`, `state`, `events`
or `description` member of an entity instance) belonged to version 1 and are
rejected with a message naming the version.

```yaml
schema_version: 2

device:
  id: er_multi_io            # identifier, equals the file name
  name: Multi I/O node       # human readable name
  description: ...           # optional, one sentence
  profile: escape_room_node  # optional, defconfig/<profile>.defconfig

entities:                    # at least one entity instance
  - id: out1
    name: Output 1
    type: output             # contracts/entities/output.yaml
  - id: in1
    name: Input 1
    type: input
commands: [...]              # device-level commands (may be empty)
parameters: [...]            # device-level parameters (may be empty)
canopen: {...}               # optional, see 3.7
```

### 3.1 Entities and entity types

An entity is one addressable part of the device model. An entity instance is
`{id, name, type}`; `type` names an entity type document
(`contracts/entities/<type>.yaml` or a file of the same name in an entity
directory passed with `--entities-dir`). The type, not the device model,
defines the state fields, the events, the commands, the parameters, the
presentation kind and the Home Assistant integration of the entity
(`docs/ESCAPE_ROOM_POC.md` §4.1).

An entity type document (`schema_version: 1`) defines the reusable half:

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
events: []                  # bare identifier or {id, description?, data?: [value fields]}
commands: [...]
parameters: [...]
integration: ...            # optional, see 3.1.2
```

`kind` may be declared on `type` or at the top level of the document; it
defaults to `sensor`. The instance carries the `id` and the `name`; everything
else comes from the referenced type. Entity types are validated by
`tools/codegen/entity_type.py` against `contracts/entities/schema.json`: the
type identifier matches the file name, identifiers are unique in their scope,
defaults match their declared type and range, and the integration block fits
the state fields.

#### 3.1.1 Events

An event is either a bare identifier (`activated`) or an object:

```yaml
events:
  - id: tag_detected
    description: A tag was presented to the reader.
    data:
      - id: uid
        type: string
```

`data` is a list of value fields (as in 3.4) describing the event payload. A
bare string is shorthand for an object with only `id`.

#### 3.1.2 Integration entities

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
its wire name is `<entity>.<command>` (`out1.set`, `out1.pulse`). A command
declared by the device keeps the plain identifier. No wire name may be longer
than 48 characters (`HQ_INTEGRATION_COMMAND_NAME_MAX_LEN`).

Every device implicitly has three device-level commands:

| Command | Parameters | Meaning |
| --- | --- | --- |
| `configure` | `entity` (string, optional), `id` (string, required), `value` (string, required) | write a configuration parameter |
| `game` | `active` (bool, required) | set whether the game is active |
| `reset` | none | clear the fail-safe state |

A contract that declares its own `configure`, `game` or `reset` at device level
is rejected. An entity type may declare `reset` or `game`: its wire name is
`<entity>.<command>`. The commands are part of every generated header and are
listed under `device_commands` of the catalogue.

Fail-safe is a latch. `reset` clears it, and so may the application (its
heartbeat watchdog, when the heartbeat returns) while the game is still active.
Clearing the latch moves no output and does not change whether the game is
active. Loss of the heartbeat sets the latch and keeps the game active; after a
`reset` with the heartbeat still missing, the latch is set again one timeout
later. While it is latched,
`set` and `pulse` of an `output` entity are rejected with code `failsafe`;
`configure` stays allowed and a changed parameter of an entity is applied to
its fail-safe position at once.

Entering fail-safe cancels a running pulse of an `output`; with `failsafe: hold`
the output returns to its state from before the pulse. `reset` turns every
`output` logically off and cancels its pulse.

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
installed hardware). An entity type parameter belongs to each entity instance
and is keyed `<entity>.<parameter>`. They are validated by the application
against the contract - the generated header carries the default value and the
allowed range.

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

State fields, event data fields, command parameters and configuration
parameters share one definition:

| Member | Required | Meaning |
| --- | --- | --- |
| `id` | yes | Identifier: `[a-z][a-z0-9_]*`, unique per entity / event / command / document |
| `type` | yes | `bool`, `uint`, `int`, `float`, `string` or `enum` |
| `description` | no | One sentence, copied into the metadata skeleton |
| `unit` | no | Unit of a numeric value (`ms`, `percent`, ...) |
| `values` | enum only | Allowed values, in declaration order; required for `enum`, forbidden otherwise |
| `default` | no | Default value; its type must match `type` and it must lie inside `min`/`max` |
| `min`, `max` | no | Inclusive range of a numeric value, within the C type of `type` (`uint32_t`, `int32_t`, finite float); forbidden for `bool`, `string` and `enum` |
| `max_length` | no | `string` only: longest value in bytes, 1..255. A state field or configuration parameter without it holds 32 bytes; a command parameter or event field without it is not limited. A longer value is rejected (`invalid_param`), and a default must fit |
| `required` | command parameters only | The parameter must be present in the command payload |

### 3.5 Profiles and the catalogue

A **presentation profile** gives an entity type a function label and aliases
for the commands and events Node-RED shows to the operator. Adding a profile is
data: the firmware never learns whether an output drives a lock or a light.
The profiles live in `contracts/entities/profiles.yaml` (`schema_version: 1`,
`contracts/catalog.schema.json`):

```yaml
schema_version: 1

profiles:
  lock:
    label: Lock
    type: output
    failsafe: "off"          # default written to the failsafe parameter
    commands:
      lock: {command: set, params: {"on": true}}
      unlock: {command: set, params: {"on": false}}
    events: {}

  light:
    label: Light
    type: output
    commands:
      pulse: {command: pulse, from_caller: [ms]}   # the caller gives ms
    events: {}

  contact:
    label: Contact
    type: input
    commands: {}
    events:
      opened: activated      # alias -> event of the entity type
      closed: deactivated
```

A profile has `label`, `type` (an existing entity type) and the command/event
alias maps (which may be empty), plus optional `description` and `failsafe`.
Every command alias names an existing command of the type and only parameters
of that command. `params` fixes parameter values: each has the declared type,
lies in `min`/`max` or is one of the enum `values`, and fits the C type.
`from_caller` lists the parameters the user of the alias supplies. A required
parameter is in one of the two, and no parameter is in both. Every event alias
names an existing event. `failsafe` is only
allowed when the type declares a `failsafe` parameter, and its value must be
one of that parameter's enum values.

The **catalogue** is the JSON document Node-RED loads to understand the
platform without a firmware change. `generate.py --catalog FILE` writes one
document from every entity directory:

```json
{
  "catalog_version": 1,
  "entity_types": {"input": { ... }, "output": { ... }, ...},
  "profiles": {"lock": { ... }, "light": { ... }, "contact": { ... }}
}
```

`entity_types` maps a type identifier to the full entity type document;
`profiles` maps a profile identifier to the merged profiles of the entity
directories (first definition wins). The document is validated against
`contracts/catalog.schema.json` before it is written. The Node-RED package that
loads the catalogue is not implemented yet.

### 3.6 Validation rules

`tools/codegen/contract.py` enforces, in this order:

1. the document is valid YAML and not empty;
2. `schema_version` is 2 - a version 1 document (inline entity definitions)
   fails with a message that names its version;
3. the document matches `contracts/devices/schema.json` (shape, required
   members, value domains, unknown members rejected - a new section must be
   added to the schema first);
4. every entity `type` resolves to a type document: the `--entities-dir`
   directories, the `entities/` directory of the device's contract tree and
   the repository `contracts/entities/` are searched in this order;
5. the semantic rules the schema cannot express:
   * `device.id` equals the file name;
   * entity, command and parameter identifiers are unique in their scope, the
     scoped command wire name is at most 48 characters and neither the device
     nor an entity type declares its own `configure`; the device does not
     declare `game` or `reset`;
   * the `integration` block of a referenced type fits the state fields of
     that type and the commands of the device;
   * a `default` matches the declared type and lies inside `min`/`max`;
   * `min` is not greater than `max`;
   * `default`, `min` and `max` of a `uint` are integers in 0..4294967295, of
     an `int` integers in the int32 range; `min` and `max` of a `float` are
     finite;
   * `values` holds no duplicates;
   * `required` is only used on command parameters.

All findings of a document are reported in one error, not only the first one.
Entity types are validated by the same rules in `tools/codegen/entity_type.py`
(against `contracts/entities/schema.json`), profiles and catalogues by
`tools/codegen/catalog.py` (against `contracts/catalog.schema.json`).

### 3.7 The `canopen` section

Optional, and only read by the CANopen outputs of the generator. Every member is
optional and unknown members are rejected.

```yaml
canopen:
  vendor_id: 0x1234              # identity 0x1018:1, default 0
  product_code: 0x42             # identity 0x1018:2, default: hash of device.id
  extra_tpdo_cob_ids: [0x1C0]    # COB-ID bases of TPDO5 onwards, in TPDO order
  tpdo_event_timer_ms: 1000      # default 1000, 0 = off, at most 65535
```

| Member | Range | Meaning |
| --- | --- | --- |
| `vendor_id` | 0..4294967295 | CANopen vendor ID |
| `product_code` | 0..4294967295 | overrides the default: the first 8 hex digits of SHA-256 of `device.id` |
| `extra_tpdo_cob_ids` | list of 11-bit bases | needed when the mapping has more than four TPDOs; the accepted bases are listed in `docs/CAN.md` |
| `tpdo_event_timer_ms` | 0..65535 | period after which an unchanged TPDO is repeated |

The revision number of the identity is `contract_rev`, so it has no member. The
CAN node id is not part of the contract: the node takes it at run time. All
members written in a contract are part of `contract_rev`.

## 4. MQTT contract

`contracts/mqtt.asyncapi.yaml` is an AsyncAPI 3.0 document. It describes the
topic namespace of `03-protokoly-i-kontrakty.md` section 5 and the JSON payloads
of the messages. Current `info.version`: `3.0.0`.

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
| `screen_command` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/cmd/{name}` | 1 | no |
| `screen_state` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/state` | 1 | yes |
| `screen_event` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/event` | 1 | no |
| `screen_availability` | `hq/v1/{site_id}/{room_id}/screen/{screen_id}/availability` | 1 | yes |

The eight device and game-controller topics are the **core set of contract v1**:
`tools/codegen/asyncapi.py` (`REQUIRED_ADDRESSES`) fails the validation when one
of them disappears, so a consumer cannot lose a topic silently. Contract 3.0.0
removed the former puzzle-specific channels; CAN nodes behind a gateway use the
same device channels as every other child device.

### 4.3 Payload conventions

Every payload is JSON and carries:

| Member | Meaning |
| --- | --- |
| `v` | Schema version of the payload; `1` in this contract |
| `ts` | Milliseconds since the Unix epoch (`meta` has none: it never changes at run time) |
| `seq`, `event_id` | Event payloads: monotonic sequence number and event identity for de-duplication |
| `uptime_ms`, `reconnects` | Health payloads: uptime of the device and sessions re-established since it started |
| `free_heap_bytes` | Health payloads: free heap, absent when the platform reports no heap statistic |
| `command_id`, `corr_id`, `expires_at` | Command payloads: idempotency key, correlation identifier, expiry |
| `corr_id`, `ok`, `code`, `error` | Command results: the correlation identifier of the request and the outcome |
| `response` | Command results: the response document of the command handler |

Commands are idempotent (QoS1 may deliver a duplicate), never retained, and a
command that arrives after `expires_at` is rejected. State, meta, availability
and the puzzle/screen state are retained; events and commands are not.

##### Command result codes

`code` of `command_result_payload` is always a string. `nodered` below is
`hq_nodered`, the integration that publishes the result; `entity` is
`hq_entity` (and its adapter `hq_entity_mqtt`); `gateway` is `hq_can_gateway`,
answering for a CAN node.

| `code` | Produced by | Meaning |
| --- | --- | --- |
| `ok` | nodered, entity, gateway | the command was carried out |
| `rejected` | nodered, entity | the handler refused or failed the command and gave no more specific code |
| `error` | nodered | the handler response was invalid, or no context was available to defer the command |
| `unknown_command` | nodered, entity, gateway | the device has no command of this name, or no handler |
| `malformed` | nodered | the command envelope could not be read |
| `expired` | nodered | the command arrived after `expires_at` |
| `timeout` | nodered, gateway | a deferred command was not completed in time, or the CAN node did not answer the SDO transfer |
| `invalid_param` | entity, gateway | a parameter is missing, unknown or out of range (SDO abort `0x06090030` out of range, `0x08000020` otherwise) |
| `failsafe` | entity, gateway | the command drives an output while fail-safe is latched (SDO abort `0x08000022`) |
| `busy` | gateway | the command queue of the node is full |
| `no_memory` | gateway | the command could not be copied |
| `unsupported` | gateway | the command was delivered without a way to defer its result |
| `revision_mismatch` | gateway | the node runs another revision of its contract than the gateway was built with; nothing was sent to it |
| `sdo_abort` | gateway | any other SDO abort, including a CAN node that is not NMT operational (`0x08000021`) and a command the gateway gave up because the node restarted or left its slot (`0x08000000`) |

When the gateway result comes from an SDO abort, `response` also carries the
abort code as a string of eight hex digits:

```json
{"code": "sdo_abort", "abort": "0x06010002"}
```

A CAN node that is not operational aborts a command with `0x08000021` (local
control) and not with `0x08000022` (device state): the gateway sees only the
abort code, and `0x08000022` has to mean `failsafe` alone.

#### 4.3.1 `meta`: identity and entity instances

`meta` describes one firmware variant, so it is constant at run time and has no
timestamp:

```json
{
  "v": 1,
  "device_type": "er_multi_io",
  "contract_rev": "3f9c1a02",
  "fw_version": "0.4.0",
  "name": "Multi I/O node",
  "via": "gw-9c4f0a1b2c3d",
  "entities": [
    {"id": "out1", "type": "output", "name": "Output 1"},
    {"id": "in1", "type": "input", "name": "Input 1"}
  ]
}
```

* `device_type` is the device contract identifier, `contract_rev` the
  `HQ_CONTRACT_<ID>_REV` of the generated header, `fw_version` the firmware
  version;
* `name` and the per-entity `name` are the human readable names of the contract;
* `unsupported` (gateway children only) is `true` when the gateway has no
  contract for the product of the node; `entities` is then empty;
* `revision_mismatch` (gateway children only) is `true` when the gateway has a
  contract for the product but of another revision than `contract_rev`;
  `entities` are those of the gateway's contract, and no `state` or `event`
  follows;
* `via` is the gateway that publishes the document on behalf of a child device
  (a CAN node) and is absent when the device talks to the broker itself;
* `entities` lists the entity instances in contract order, with their entity
  type identifiers.

#### 4.3.2 `state`: one document per device

`state` is one retained document per device, because a retained topic holds one
message:

```json
{
  "v": 1,
  "ts": 1766000000000,
  "failsafe": false,
  "entities": {"out1": {"on": true}, "in1": {"active": false}},
  "params": {"out1.failsafe": "off"}
}
```

* `failsafe` is true while the device is in its fail-safe state after the loss
  of the game controller; a `reset` clears it, and so does a returning heartbeat
  while the game is active;
* `entities` maps every entity instance identifier of the contract to the named
  state fields of that instance;
* `params`, when present, carries the configuration parameters, keyed by
  `<entity>.<parameter>` for an entity parameter and by the plain identifier for
  a device parameter;
* `events_lost` (`{"count": n}`) is an extra member of `entities` of a CAN
  child whose event FIFO overflowed (`docs/CAN.md`);
* `game_sync` (`{"pending": true}`) is an extra member of `entities` of a CAN
  child to which the gateway could not yet write the game state; the gateway
  answers `game` with `ok` when it has accepted it and retries each node
  (`docs/CAN.md`);
* `rejected_nodes` (node ids without a slot) and `oversize_state_nodes` (how
  many nodes have a state too large to publish) are members a CAN gateway adds
  to its own document.

#### 4.3.3 Command names

A command of an entity instance is addressed as `<entity>.<command>` on
`hq/v1/<site_id>/<device_id>/cmd/<name>` (`out1.set`, `out1.pulse`); a
device-level command (`configure`, `game`, `reset`) keeps the plain
identifier. The result topic carries the same `<name>`.

#### 4.3.4 Availability: birth message and broker last will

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

#### 4.3.5 `event`: a discrete event of one entity

`event` is never retained and is published at QoS 1, so a consumer may see it
twice; `seq` and `event_id` are what makes it de-duplicable:

```json
{
  "v": 1,
  "ts": 1766000000000,
  "seq": 7,
  "event_id": "000004d2-7",
  "entity": "reader",
  "name": "tag_detected",
  "data": {"uid": "04a1b2c3"}
}
```

* `entity` names the entity instance, `name` the event of its entity type;
* `data` is the JSON object of the event data fields and is absent when the
  event carries none;
* `seq` is monotonic per device and advances only when the event is published.
  It never wraps: a device whose counter is exhausted stops publishing events
  instead of numbering one 1 again, which a consumer would de-duplicate as the
  first event of its boot;
* `event_id` is `<boot id>-<seq>`. The boot id identifies the start of the
  device (in `hq_nodered` a random number drawn at `hq_integration_init()`, in
  eight hex digits), so the first event after a restart is not de-duplicated as
  an event of the previous boot;
* the `data` of an event of a CAN child also holds an `event_id`,
  `<device_id>-<node boot id>-<seq>` (`docs/CAN.md`), which stays the same when
  the gateway reads the record again; de-duplicate CAN events on it.

#### 4.3.6 `health`: periodic liveness and diagnostics

`health` is published at QoS 0 and never retained; it is diagnostics, not part
of the availability contract:

```json
{
  "v": 1,
  "ts": 1766000000000,
  "uptime_ms": 95000,
  "reconnects": 2,
  "free_heap_bytes": 184320
}
```

* `ts` is the device clock at the snapshot (the wall clock once the controller
  heartbeat has been seen, the uptime before it);
* `uptime_ms` is the monotonic uptime of the device at the same snapshot;
* `reconnects` counts the times the device re-established its broker session
  since it started;
* `free_heap_bytes` is present only on a platform that reports a free heap
  (`osal_task_get_free_heap_bytes()`); the host build has none and leaves the
  member out;
* `fw_version` and `rssi_dbm` are optional and not sent by `hq_nodered` today.

### 4.4 Validation rules

`tools/codegen/asyncapi.py` checks:

1. `asyncapi` is a 3.x version string, `info.title` and `info.version` exist;
2. every channel has an address inside `hq/v1/`, a valid `x-hq-qos`, a boolean
   `x-hq-retained` and, when present, a boolean `deprecated`;
3. every placeholder of an address is declared in the channel `parameters`, and
   every declared parameter is used by the address;
4. every `$ref` points at an existing message, parameter, channel or payload
   schema, and every payload schema's required members are declared;
5. every channel is used by at least one operation, and every operation has an
   `action` of `send` or `receive`;
6. the core topic set of contract v1 is present.

## 5. Code generation

### 5.1 Command line

```bash
# one device, default MQTT contract (contracts/mqtt.asyncapi.yaml); the entity
# types are resolved from the device's contract tree and contracts/entities/
python tools/codegen/generate.py contracts/devices/er_multi_io.yaml --out build/gen

# several devices at once; the topic header is written once
python tools/codegen/generate.py contracts/devices/*.yaml --out build/gen

# a product contract tree with its own entity types (repeatable option)
python tools/codegen/generate.py product/devices/my_device.yaml --out build/gen \
    --entities-dir product/entities --entities-dir shared/entities

# the Node-RED catalogue of every entity directory (no device header needed)
python tools/codegen/generate.py --catalog build/gen/catalog.json \
    --entities-dir product/entities

# validate only (no output) - the CI schema gate; --contracts selects a
# contract tree, --entities-dir adds extra entity type directories (repeatable)
python tools/codegen/validate.py
python tools/codegen/validate.py --contracts product/ --entities-dir shared/entities
```

Options of `generate.py`:

| Option | Meaning |
| --- | --- |
| `DEVICE.yaml ...` | device contracts to generate from |
| `--out DIR` | write `hq_mqtt_topics.h` and `hq_contract_<id>.h` |
| `--canopen-od DIR` | write `OD.c`, `OD.h` and `hq_contract_<id>_canopen.h`; exactly one device |
| `--gateway-table FILE` | write one gateway decode table header for all given devices; at least one device |
| `--catalog FILE` | write the Node-RED catalogue; needs no device |
| `--asyncapi PATH` | MQTT contract used with `--out`, default `contracts/mqtt.asyncapi.yaml` |
| `--entities-dir DIR` | extra entity type directory, repeatable (2.1) |
| `-h`, `--help` | print the options |

At least one device or `--catalog` is required, and a device needs `--out`,
`--canopen-od` or `--gateway-table`.

```bash
# object dictionary of one CAN node and the gateway table of two node types
python tools/codegen/generate.py contracts/devices/er_multi_io.yaml --canopen-od build/gen/canopen
python tools/codegen/generate.py contracts/devices/er_multi_io.yaml \
    contracts/devices/er_rfid_node.yaml --gateway-table build/gen/hq_can_gateway_table.h
```

Both tools resolve an entity `type` through the `--entities-dir` directories,
then the `entities/` directory of the device's contract tree
(`contracts/entities/` for the repository), then the repository
`contracts/entities/` fallback. They exit with status 1 and print `error: ...`
on stderr when a contract is invalid; `generate.py` writes nothing in that case.
`validate.py` validates every device descriptor of the tree, every entity type
and profile document of the entity directories, and the MQTT contract.

### 5.2 Generated files

`hq_mqtt_topics.h` (from the AsyncAPI contract):

| Symbol | Meaning |
| --- | --- |
| `HQ_MQTT_TOPIC_VERSION`, `HQ_MQTT_TOPIC_PREFIX` | Contract version and the `hq/v1/` namespace |
| `HQ_MQTT_TOPIC_COUNT` | Number of topics |
| `HQ_MQTT_TOPIC_<CHANNEL>` | Topic template of one channel, e.g. `HQ_MQTT_TOPIC_DEVICE_STATE` |
| `hq_mqtt_topic_meta_t`, `hq_mqtt_topic_table()` | Table of name, template, QoS and retention |

`--canopen-od` and `--gateway-table` outputs are described in `docs/CAN.md`.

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
| `hq_contract_<id>_integration_entities*` (under `HQ_CONTRACT_INTEGRATION_ENTITIES`) | Home Assistant integration entity table |
| `hq_contract_<id>_entity_table` (under `HQ_CONTRACT_ENTITY_TABLE`) | `hq_entity` descriptor table |
| `HQ_CONTRACT_<ID>_{STORAGE_COUNT,STRING_BYTES}` (under `HQ_CONTRACT_ENTITY_TABLE`) | Size of the `hq_entity_init()` storage array and the string bytes it includes |

The `<ENTITY>`, `<FIELD>`, `<COMMAND>` and `<PARAM>` fragments are the
identifiers of the contract, upper-cased. Enum values are emitted as a
`|`-separated `_VALUES` string plus a `_VALUE_COUNT`; an enum `default` becomes
`_DEFAULT_NAME` (the value) and `_DEFAULT_INDEX` (its position in `values`),
while every other type emits a `_DEFAULT` literal of its C type (`60000u`,
`true`, `"text"`).

`HQ_CONTRACT_<ID>_REV` is computed by `contract.contract_rev()`: the SHA-256 of
the canonical JSON (sorted keys, no whitespace) of the effective contract:

- `format`: `CONTRACT_FORMAT_VERSION`, raised when the generator changes its
  wire output in a way the other members do not show;
- `defaults`: the default string `max_length` (32), TPDO event timer (1000 ms)
  and TPDO1..4 COB-ID bases, and the commands that drive an output;
- `device`, `entities`: the device document and every entity type document it
  references, as written;
- `model`: the model built from them, including the implicit device commands.

Key order in the YAML does not change it; a change of any member above does. It
is the `contract_rev` of the `meta` payload and the revision object of the
CANopen identity.

Every symbol is prefixed with the contract identifier and the headers are
self-contained C99, so two generated headers can be included by the same
translation unit. The metadata skeleton is what a transport turns into the
`meta` payload and what a configuration loader validates the stored parameters
against; it contains the tables (`entities`, `state`, `events`, `commands`,
`parameters`) and the `static inline` accessor that returns them.

The catalogue written by `generate.py --catalog` is the JSON document of 3.5,
validated against `contracts/catalog.schema.json`; it is a build artefact, never
committed.

### 5.3 Build integration

`cmake/codegen.cmake` adds the generation rule to a CMake target:

```cmake
include(${HQ_REPO_ROOT}/cmake/codegen.cmake)
hq_codegen_require_python()
hq_codegen_contract_header(
  ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
  HQ_CONTRACT_ER_MULTI_IO_HEADER
)

add_executable(contract_demo demo.c ${HQ_CONTRACT_ER_MULTI_IO_HEADER})
target_include_directories(contract_demo PRIVATE ${HQ_CODEGEN_OUT_DIR})
```

* the header is listed as a source of the target, so it is generated before the
  compiler runs and a change of the contract (or of the generator) triggers a
  regeneration;
* the rule passes `--entities-dir ${HQ_ENTITY_CONTRACTS_DIR}` and lists every
  entity document, the schemas and the generator modules in `DEPENDS`, so
  editing an entity type regenerates every device header that references it;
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
| Contracts job (`build.yml`) | `python3 tools/codegen/validate.py` | every device descriptor, entity type, profile document and the MQTT contract |
| Contracts job (`build.yml`) | `python3 tools/codegen/generate.py contracts/devices/*.yaml --out build/gen` | the documented generator invocation |
| Unit tests (`tools_tests`) | `pytest tests/tools` | generator and validator behavior, valid and invalid documents, profiles and catalogue |
| POSIX build | `contract_demo` target | the generated header compiles in an example |

The pytest suite (`tests/tools/test_codegen.py`) covers the accepted documents
(the contracts of the repository) and one failing case per documented rule -
schema violations, duplicate identifiers, typed default values, ranges, the
file-name convention, the topic structure, profile references - plus the
compile-and-run check of the generated header.

## 7. Extending the format

1. **New member of a device descriptor**: add it to `contracts/devices/schema.json`, extend
   `tools/codegen/contract.py` (model plus semantic checks) and
   `tools/codegen/cheader.py` (rendering), and add tests. The schema rejects
   unknown members on purpose, so a document cannot carry a section the
   generator ignores.
2. **New entity type**: add `contracts/entities/<type>.yaml` (or put it in a
   product entity directory passed with `--entities-dir`); a device references
   it as `type: <type>`. A new profile is an entry in `profiles.yaml`; the
   catalogue picks both up without a tool change.
3. **New topic**: add a channel with `x-hq-qos`, `x-hq-retained`, its
   parameters and messages, add the operation that uses it, and regenerate.
   The topic identifier appears in `hq_mqtt_topics.h` automatically.
4. **New device**: add `contracts/devices/<id>.yaml`; the file name is the
   contract identifier and the generated header name.
5. **Breaking change of a format**: bump `schema_version` (device descriptor or
   entity type descriptor), `catalog_version` (catalogue) or the AsyncAPI
   `info.version` (topics). There is no migration path: the project has no
   products yet, and a stale document must fail validation instead of being
   silently accepted.
