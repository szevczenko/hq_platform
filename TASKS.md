# TASKS — Escape-room POC

Source: `docs/ESCAPE_ROOM_POC.md` (architecture, decisions D1–D5, work packages
ER-01…ER-12). Rules of the repository: `docs/ARCHITECTURE_BACKLOG.md` §2.1–2.3.

Project info:

- Language: C99 (firmware), Python 3 (tooling), JavaScript (Node-RED package in `nodered/`).
- Build: `bash scripts/posix_build.sh`
- Test: `ctest --test-dir build_posix --output-on-failure`
- Gates named in the tasks:
  - deps: `python3 tools/check_deps.py --strict`
  - profiles: `bash scripts/check_profiles.sh`
  - tools: `python3 -m pytest tests/tools -q`
  - contracts: `python3 tools/codegen/validate.py`
  - broker: `bash scripts/validate_broker_integration_tests.sh` (needs local containers; report NOT RUN when they are absent, never claim it passed)
  - nodered: `npm test --prefix nodered`
- ESP-IDF builds run only when `IDF_PATH` is set; without it report them as skipped.
- Status on 2026-12-28: TASK-601…TASK-649 are done. TASK-669 (ESP OSAL timer: safe deletion) and TASK-670 (periodic health) were added during ER-03 and are done; their ids are taken.
- ER-13 (TASK-671…TASK-703) holds the fixes from the review of 2026-12-28 and comes before ER-08.
- ER-14 (TASK-704…) holds platform cleanups found afterwards; it can run before or alongside ER-08.
- Task order in this file is the execution order; ids are not.
- Task ids are for this file. Do not write them in code or comments; commit messages cite the `ER-nn` package.
- Adding a component always touches, in this order: `tools/layers.yml`, the component `Kconfig` sourced from the root `Kconfig`, `cmake/hq_components.cmake`, the component `CMakeLists.txt` (ESP and host branch), `docs/ARCHITECTURE.md`, `tests/tools/test_kconfig_symbols.py`.

---

# ER-01 — MQTT client

## [x] TASK-601 — Publish with a retain flag

`hq_mqtt` cannot publish a retained message.

Requirements:
- add `bool mqtt_app_publish(const char *topic, const char *message, int qos, bool retain)` to `src/connectivity/hq_mqtt/include/mqtt_app.h` and `src/connectivity/hq_mqtt/mqtt_app.c`,
- `mqtt_app_post_data()` stays and calls it with `retain = false`,
- extend `tests/mqtt/mqtt_functional_test.c`: a retained message is delivered to a subscriber that subscribes after the publish; a non-retained one is not.

Definition of Done:
- build passes,
- `ctest` passes, broker gate run or reported NOT RUN,
- no caller of `mqtt_app_post_data()` changed.

## [x] TASK-602 — Subscriptions that survive reconnects and can be registered from any context

`mqtt_app_subscribe()` blocks and fails when called from the connect callback.

Requirements:
- add `bool mqtt_app_subscribe_persistent(const char *topic, int qos, mqtt_message_callback_t callback)` in `mqtt_app.h` / `mqtt_app.c`: non-blocking, callable before the connection exists and from the connect callback, re-sent by the client on every (re)connect,
- add `bool mqtt_app_unsubscribe_persistent(const char *topic)`,
- `mqtt_app_subscribe()` keeps its behaviour,
- tests in `tests/mqtt/mqtt_functional_test.c`: registered before connect; registered from the connect callback; still delivered after a forced reconnect.

Definition of Done:
- build passes,
- `ctest` passes, broker gate run or NOT RUN.

## [x] TASK-603 — Configurable subscription count and wildcard filters

Requirements:
- replace `#define MAX_SUBSCRIPTIONS 10` in `src/connectivity/hq_mqtt/mqtt_app.c` with Kconfig `HQ_MQTT_MAX_SUBSCRIPTIONS` (int, default 10, range 4..64) in `src/connectivity/hq_mqtt/Kconfig`,
- a subscription whose filter contains `+` or `#` dispatches every matching topic to its callback; add a unit test of the matcher (levels, trailing `#`, no match across `/`),
- update `tests/tools/test_kconfig_symbols.py`.

Definition of Done:
- build passes, `ctest` passes, tools and profiles gates pass.

## [x] TASK-604 — Escape-room gateway uses retain and persistent subscriptions

Requirements:
- `examples/escape_room/escape_room_gateway.c`: publish through `mqtt_app_publish()` honouring the `retain` argument; subscribe with `mqtt_app_subscribe_persistent()`; delete the "flag the connect and subscribe from the loop" workaround,
- `examples/escape_room/README.md`: mark findings 1 and 2 as resolved.

Definition of Done:
- build passes, `ctest -L escape_room` passes, profiles gate passes.

---

# ER-02 — Contract v2

## [x] TASK-605 — Entity type documents

Requirements:
- create `contracts/entities/schema.json` (JSON Schema 2020-12): `schema_version`, `type.id`, `type.name`, `state[]`, `events[]`, `commands[]`, `parameters[]`, value fields as in `docs/CONTRACTS.md` §3.4,
- create `contracts/entities/input.yaml`, `output.yaml`, `rfid_reader.yaml`, `puzzle.yaml` with the state, events, commands and parameters of `docs/ESCAPE_ROOM_POC.md` §4.1 (`puzzle` = the puzzle entity and commands of today's `contracts/devices/puzzle_rfid.yaml`),
- create `tools/codegen/entity_type.py` (load, schema check, semantic checks: file name equals `type.id`, unique ids, typed defaults, ranges),
- `tools/codegen/validate.py` validates every file in `contracts/entities/`,
- tests in `tests/tools/test_codegen.py`: the four files are valid; one failing case per rule.

Definition of Done:
- contracts and tools gates pass.

## [x] TASK-606 — Events with data fields

Requirements:
- an event in an entity type is an object `{id, description?, data?: [value fields]}`; a bare string stays accepted as `{id}`,
- `rfid_reader.tag_detected` declares `data: [{id: uid, type: string}]`,
- extend `contracts/entities/schema.json`, `tools/codegen/entity_type.py`, tests.

Definition of Done:
- contracts and tools gates pass.

## [x] TASK-607 — Device contract v2: entity instances reference types

Requirements:
- `contracts/devices/schema.json`: `schema_version: 2`; an entity is `{id, name, type}` where `type` names an entity type; inline `state`/`events` are no longer allowed; device-level `commands` and `parameters` stay,
- `tools/codegen/contract.py` resolves types from `contracts/entities/` and from extra directories; `tools/codegen/generate.py` and `validate.py` accept a repeatable `--entities-dir`,
- move the entity definitions of `contracts/devices/rgb_lamp.yaml` to `contracts/entities/rgb_light.yaml` (including its `integration` block) and of `puzzle_rfid.yaml` to references (`puzzle`, `output`),
- the generated header keeps every existing `HQ_CONTRACT_<ID>_ENTITY_*`, `_STATE_*` and integration-entity symbol used by `examples/common/contract_demo.c`, `examples/smart_home_ha` and `tests/hq_homeassistant`,
- a version 1 document fails validation with a message naming the version,
- `cmake/codegen.cmake`: pass the entities directory and add the entity files to `DEPENDS`.

Definition of Done:
- build passes, `ctest` passes, contracts and tools gates pass.

## [x] TASK-608 — Entity-scoped commands and parameters

Requirements:
- commands and parameters declared by an entity type belong to each instance; the wire name of a command is `<entity>.<command>`, of a device-level command the plain id,
- the generator rejects a wire name longer than 48 characters (`HQ_INTEGRATION_COMMAND_NAME_MAX_LEN`),
- every device implicitly has the device-level command `configure` with params `entity` (string, optional), `id` (string, required), `value` (string, required); a contract that declares its own `configure` is rejected,
- `tools/codegen/cheader.py`: emit `HQ_CONTRACT_<ID>_CMD_<ENTITY>_<COMMAND>` with `_ID` (wire name), `_PARAM_*`, and `HQ_CONTRACT_<ID>_PARAM_<ENTITY>_<PARAM>_*`; device-level symbols unchanged,
- tests: generated header compiles; name-length and duplicate rejections.

Definition of Done:
- build passes, contracts and tools gates pass.

## [x] TASK-609 — Contract revision

Requirements:
- the generator computes `contract_rev`: first 8 hex digits of SHA-256 over the canonical JSON (sorted keys) of the device document and every entity type it references,
- emit `HQ_CONTRACT_<ID>_REV` (string) and `HQ_CONTRACT_<ID>_REV_U32`,
- tests: stable across runs and key order; changes when a referenced entity type changes.

Definition of Done:
- tools gate passes, build passes.

## [x] TASK-610 — MQTT contract: meta, state document, command names

Requirements:
- `contracts/mqtt.asyncapi.yaml`: `meta_payload` = `{v, device_type, contract_rev, fw_version, name?, via?, entities: [{id, type, name?}]}`; `state_payload` = `{v, ts, failsafe: bool, entities: {<entity id>: {<field>: value}}, params?: {...}}`; document `<entity>.<command>` on `device_command`; mark the three `puzzle_*` channels `deprecated: true`; bump `info.version`,
- `tools/codegen/asyncapi.py` and `tests/tools/test_codegen.py` follow,
- no C code changes in this task.

Definition of Done:
- contracts and tools gates pass, build passes.

## [x] TASK-611 — Presentation profiles and the Node-RED catalogue

Requirements:
- create `contracts/entities/profiles.yaml`: profiles `lock`, `light` (for `output`) and `contact` (for `input`): label, aliases of commands and events (`unlock` → `set {on:false}` etc.), default `failsafe`,
- create `contracts/catalog.schema.json` and `tools/codegen/catalog.py`; `generate.py --catalog <file>` writes one JSON: `{catalog_version, entity_types: {...}, profiles: {...}}` from all entity directories,
- tests: output validates against the schema; contains the four base types and three profiles.

Definition of Done:
- tools and contracts gates pass.

## [x] TASK-612 — Reference device contracts and documentation

Requirements:
- create `contracts/devices/er_rfid_node.yaml` (1 `rfid_reader`), `er_multi_io.yaml` (`out1..out4`, `in1..in4`), `er_gateway.yaml` (`rfid`, `in1`, `in2`, `out1`, `out2`),
- rewrite `docs/CONTRACTS.md` §2–§5 and `contracts/README.md` for version 2 (entity types, profiles, catalogue, `contract_rev`, `--entities-dir`).

Definition of Done:
- contracts and tools gates pass.

---

# ER-03 — `hq_nodered` integration

## [x] TASK-613 — `hq_integration` API: identity, events, controller heartbeat

Requirements:
- `src/integrations/hq_integration/include/hq_integration.h`:
  - `hq_integration_config_t` and `hq_integration_child_t` gain `device_type`, `contract_rev`, `fw_version`, `meta_entities_json` (all optional), the config also `room_id`,
  - `hq_integration_result_t hq_integration_publish_event(const char *entity, const char *name, const char *data_json)` and `hq_integration_publish_child_event(const char *device_id, ...)`,
  - `typedef void (*hq_integration_heartbeat_fn_t)(uint64_t ts_ms, uint32_t seq, void *user_data)` and `hq_integration_on_controller_heartbeat(fn, user_data)`,
- `hq_homeassistant` and `hq_thingsboard` implement the three calls returning `HQ_INTEGRATION_ERR_UNSUPPORTED`,
- `tools/codegen/cheader.py`: emit `HQ_CONTRACT_<ID>_META_ENTITIES_JSON` (the `entities` array of the meta payload as a C string),
- tests: the two adapters return `UNSUPPORTED`; the generated string parses as JSON.

Definition of Done:
- build passes, `ctest` passes, deps and profiles gates pass.

## [x] TASK-614 — Component skeleton `hq_nodered`

Requirements:
- create `src/integrations/hq_nodered/` (`CMakeLists.txt`, `Kconfig` with `HQ_NODERED` default y if `HQ_INTEGRATION_NODERED`, `nodered_integration.c`, `README.md`); every `hq_integration_*` function returns `HQ_INTEGRATION_ERR_UNSUPPORTED` except `status`,
- register it (layers, root `Kconfig` help text of `HQ_INTEGRATION_NODERED`, registry),
- create `defconfig/posix_nodered.defconfig` (POSIX, MQTT, `HQ_INTEGRATION_NODERED`),
- `tests/config_negative/nodered_without_mqtt.defconfig`, `tests/tools/test_kconfig_symbols.py`, `docs/ARCHITECTURE.md` (layer tree, profile table).

Definition of Done:
- build passes, deps, profiles and tools gates pass.

## [x] TASK-615 — Connect, availability, meta, state

Requirements:
- `hq_integration_init()`: validate config, set the will (`availability` = `offline`, retained) through `mqtt_app_set_will()`, connect; on every connect publish `meta` then `availability` = `online`, both retained, and republish the last state,
- `hq_integration_publish_state()`: wrap the caller's object into the `state_payload` envelope and publish retained,
- `hq_integration_deinit()`: publish `offline`, disconnect,
- `hq_integration_status()` reports READY after the first `meta`,
- create `tests/hq_nodered/nodered_integration_test.c` (same structure as `tests/hq_homeassistant/ha_integration_test.c`) and `nodered_broker_test.c`; add both to `tests/CMakeLists.txt`, the broker one to `scripts/validate_broker_integration_tests.sh`.

Definition of Done:
- build passes, `ctest` passes, broker gate run or NOT RUN.

## [x] TASK-616 — Commands and results

Requirements:
- subscribe (persistent) to `hq/v1/<site>/<id>/cmd/+`; parse the `command_payload` envelope; reject an unknown `v` or a missing `command_id`/`corr_id` with a result `ok:false`,
- deliver `name` and `params` to the handler of `hq_integration_on_command()`; publish the result on `.../cmd/<name>/res` with `corr_id`, `ok`, `code`, and the handler's response,
- tests: accepted, rejected, unhandled, malformed envelope.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-617 — Idempotency window and expiry

Requirements:
- keep the last `HQ_NODERED_COMMAND_WINDOW` (Kconfig, default 16) `command_id` values with their results; a duplicate is answered from the window and not delivered again,
- wall clock = `ts` of the last controller heartbeat plus elapsed uptime; before the first heartbeat `expires_at` is not checked; afterwards a command with `expires_at` in the past is rejected with code `expired`,
- inject the uptime source for tests,
- tests: duplicate, window overflow, expired, not checked before the first heartbeat.

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-618 — Controller heartbeat

Requirements:
- when `room_id` is set, subscribe to `hq/v1/<site>/<room>/gm/heartbeat`, validate the payload, call the registered `hq_integration_heartbeat_fn_t`,
- tests: valid heartbeat delivered; malformed ignored; no subscription without `room_id`.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-619 — Events and health

Requirements:
- `hq_integration_publish_event()`: `event_payload` with monotonic `seq` and `event_id` = `<boot id>-<seq>`, QoS 1, not retained,
- periodic `health` (QoS 0) every `HQ_NODERED_HEALTH_PERIOD_S` (Kconfig, default 30, 0 = off): uptime, reconnect count, free heap when the OSAL offers it,
- tests for both payloads against the AsyncAPI schemas.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-620 — Child devices

Requirements:
- implement `add_child`, `remove_child`, `set_child_online`, `publish_child_state`, `publish_child_event`, `on_child_command` in `hq_nodered`,
- a child has its own `meta` (with `via` = gateway id), `availability`, `state`, command topics; children are re-announced on reconnect and start offline,
- one wildcard subscription covers all child commands; the gateway will also marks nothing for children, so on reconnect each child's availability is republished,
- `remove_child` publishes `offline` and clears the child's retained topics with empty retained payloads,
- tests: unit and broker (two children, command routed to the right one, removal clears retained).

Definition of Done:
- build passes, `ctest` passes, broker gate run or NOT RUN.

---

# ER-04 — Entity runtime and blocks

## [x] TASK-621 — Generated entity descriptor table

Requirements:
- `tools/codegen/cheader.py`: when `HQ_CONTRACT_ENTITY_TABLE` is defined before the include, emit `hq_contract_<id>_entity_table` (instances, their state fields, events, commands with params, parameters with default/min/max) using the types of `hq_entity.h`,
- create `src/domain/hq_entity/include/hq_entity.h` with the descriptor types only (`hq_entity_value_t`, `hq_entity_field_desc_t`, `hq_entity_command_desc_t`, `hq_entity_desc_t`, `hq_entity_device_desc_t`) and register the component `hq_entity` (domain, symbol `HQ_ENTITY`, default n),
- test: a header generated from `er_multi_io.yaml` compiles with the table and has 8 instances.

Definition of Done:
- build passes, deps, profiles and tools gates pass.

## [x] TASK-622 — `hq_entity`: state

Requirements:
- `src/domain/hq_entity/hq_entity.c`: `hq_entity_init(dev, desc, storage, capacity)` (caller-supplied storage, no allocation), `hq_entity_set_bool/uint/int/string(dev, entity, field, value)`, matching getters, change callback `hq_entity_on_state_change(dev, fn, user)` called only when a value changes,
- not thread-safe by contract (one stepping task), documented in the header,
- create `tests/hq_entity/hq_entity_test.c`, label `domain`.

Definition of Done:
- build passes, `ctest -L domain` passes, deps gate passes.

## [x] TASK-623 — `hq_entity`: events and commands

Requirements:
- `hq_entity_emit(dev, entity, event, data, count)` → event callback,
- `hq_entity_register_handler(dev, entity, fn, user)`; `hq_entity_dispatch(dev, wire_name, params, count, result)` validates the command and its typed params (required, range, enum) against the descriptor, then calls the handler; error codes `unknown_command`, `invalid_param`, `rejected`,
- tests for every error code.

Definition of Done:
- build passes, `ctest -L domain` passes.

## [x] TASK-624 — `hq_entity`: stored parameters and `configure`

Requirements:
- parameters start at the contract default; `hq_entity_param_set()` validates type and range; injected `load`/`save` callbacks persist one value by key `<entity>.<param>`,
- the device command `configure` is handled inside `hq_entity_dispatch()`,
- a parameter change calls the entity's handler hook `on_param_changed`,
- tests with an in-memory store: default, set, reload, invalid value rejected and not stored.

Definition of Done:
- build passes, `ctest -L domain` passes.

## [x] TASK-625 — `hq_entity`: game-active and fail-safe

Requirements:
- `hq_entity_set_game_active(dev, bool)` and `hq_entity_enter_failsafe(dev)` / `hq_entity_clear_failsafe(dev)`; entering calls the `on_failsafe` hook of every entity and sets the device flag reported in the state,
- no dependency on `hq_liveness`: the application wires the liveness timeout to `hq_entity_enter_failsafe()`,
- tests: hooks called once; flag set and cleared; not entered twice.

Definition of Done:
- build passes, `ctest -L domain` passes, deps gate passes.

## [x] TASK-626 — `hq_output` (io)

Requirements:
- create `src/io/hq_output/` (symbol `HQ_OUTPUT`): one output on HAL GPIO or PWM: `hq_output_init(out, cfg)`, `hq_output_set(out, on, level)`, `hq_output_pulse(out, ms, now_ms)`, `hq_output_poll(out, now_ms)`, `hq_output_set_invert(out, bool)`,
- register the component; tests in `tests/hq_output/` against the POSIX HAL (`hal_posix_inspect.h`): set, invert, pulse ends on poll.

Definition of Done:
- build passes, `ctest` passes, deps, profiles and tools gates pass.

## [x] TASK-627 — Debounced level input in `hq_input`

Requirements:
- add `src/io/hq_input/hq_level_input.c` and `include/hq_level_input.h`: `hq_level_input_init(in, cfg)`, `hq_level_input_poll(in, now_ms)`, callback on a debounced change, `invert`, `debounce_ms`,
- tests in `tests/hq_input/` (create the directory if absent): bounce shorter than the debounce time gives no change.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-628 — `hq_entity_blocks`: input and output

Requirements:
- create `src/domain/hq_entity_blocks/` (domain, symbol `HQ_ENTITY_BLOCKS`, depends on `HQ_ENTITY`, `HQ_INPUT`, `HQ_OUTPUT`),
- `hq_block_input_attach(dev, entity_id, level_input)`: state `active`, events `activated`/`deactivated`, params `invert`, `debounce_ms`,
- `hq_block_output_attach(dev, entity_id, output)`: commands `set`, `pulse`; state `on`, `level`; params `invert`, `failsafe` (`off|on|hold`); `on_failsafe` applies the parameter,
- `hq_blocks_poll(dev, now_ms)`,
- tests in `tests/hq_entity_blocks/`: command changes the HAL pin; fail-safe for each of the three values; input event on a debounced edge.

Definition of Done:
- build passes, `ctest` passes, deps, profiles and tools gates pass.

## [x] TASK-629 — `hq_entity_blocks`: RFID reader block

Requirements:
- `hq_block_rfid_attach(dev, entity_id, const hq_rfid_driver_t *drv, void *ctx)` where the driver is one function `bool poll(ctx, uint8_t *uid, size_t *len)` (present card and its UID),
- state `present`, `uid` (hex string); events `tag_detected` with `uid` once per presentation, `tag_removed`,
- no chip driver in the platform,
- tests with a fake driver.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-630 — `hq_entity_mqtt` adapter

Requirements:
- create `src/integrations/hq_entity_mqtt/` (symbol `HQ_ENTITY_MQTT`, depends on `HQ_ENTITY`, `HQ_INTEGRATION_API`): `hq_entity_mqtt_start(dev)` registers with `hq_integration_on_command()` and `hq_integration_on_controller_heartbeat()`; `hq_entity_mqtt_step(dev, now_ms)` publishes the state document on change and forwards events,
- command callbacks only queue (single-producer ring); dispatch happens in `step`, results are published from `step`. If the integration API cannot publish a result outside the callback, add the minimal API for a deferred result to `hq_integration.h` and `hq_nodered` in this task,
- JSON ⇄ typed params with cJSON,
- tests in `tests/hq_entity_mqtt/` with a stub `hq_integration`.

Definition of Done:
- build passes, `ctest` passes, deps, profiles and tools gates pass.

## [x] TASK-631 — Reference MQTT node on POSIX

Requirements:
- create `examples/escape_room/er_device.c` / `.h`: builds the entity device from a generated contract table, attaches blocks to HAL channels, runs `hq_liveness` on the controller heartbeat (counts only while the game is active), steps everything from one task,
- create `examples/escape_room/escape_room_mqtt_node.c` (thin main, contract `er_multi_io`) and `defconfig/escape_room_node_mqtt.defconfig`,
- test in `tests/escape_room/er_device_test.c` with the stub integration: command → pin; heartbeat loss while active → fail-safe; no fail-safe while inactive,
- `docs/ARCHITECTURE.md` profile table.

Definition of Done:
- build passes, `ctest -L escape_room` passes, profiles gate passes.

---

# ER-05 — CANopen mapping

## [x] TASK-632 — CANopen mapping rules in the generator

Requirements:
- create `tools/codegen/canopen_map.py`: deterministic mapping of a device contract to objects, no hand-written indices: entity k state at `0x2100+k`, commands at `0x2200+k`, parameters at `0x2300+k`, event record (`seq`, `code`, data up to 6 bytes) at `0x2400+k`, device objects `0x2000` (liveness timeout), `0x2001` (game active), `0x2002` (fail-safe flag); one TPDO per entity with state or events, packed to at most 8 bytes; commands and parameters by SDO,
- optional `canopen: {vendor_id, product_code}` in the device schema; default product code = `contract_rev`,
- reject a contract that does not fit (string state other than `uid` ≤ 7 bytes, more than 4 TPDOs without extra COB-IDs configured) with a clear message,
- document the rules in `docs/CAN.md`,
- tests in `tests/tools/test_codegen.py`.

Definition of Done:
- tools and contracts gates pass.

## [x] TASK-633 — Object dictionary generator

Requirements:
- create `tools/codegen/canopen_od.py`; `generate.py --canopen-od <dir>` writes `OD.c` / `OD.h` in the CANopenNode format for one device contract (communication objects of `examples/escape_room/canopen/OD.c` kept, application objects and PDO mapping from TASK-632), plus `hq_contract_<id>_canopen.h` with the index constants,
- `cmake/codegen.cmake`: `hq_codegen_canopen_od(<device.yaml> <out var>)`,
- test: generated OD for `er_multi_io` compiles and links with `third_party/CANopenNode`.

Definition of Done:
- build passes, tools gate passes.

## [x] TASK-634 — `hq_entity_canopen` adapter (node side)

Requirements:
- create `src/integrations/hq_entity_canopen/` (symbol `HQ_ENTITY_CANOPEN`, depends on `HQ_ENTITY`, `HQ_CANOPEN`): state change → OD entry and TPDO request; SDO write to a command object → queued `hq_entity_dispatch()`; SDO write to a parameter object → `hq_entity_param_set()` with an SDO abort code on rejection; events → event record with incremented `seq`,
- identity object `0x1018`: vendor, product code, revision = `contract_rev`, serial supplied by the caller,
- `0x2001` write → `hq_entity_set_game_active()`,
- tests in `tests/hq_entity_canopen/` on the virtual bus.

Definition of Done:
- build passes, `ctest` passes, deps, profiles and tools gates pass.

## [x] TASK-635 — Reference CAN node on the entity runtime

Requirements:
- `examples/escape_room/escape_room_node.c` becomes a thin main over `er_device` with `hq_entity_canopen` and the generated OD of `er_multi_io`; liveness on the game-master heartbeat (`0x700 + 100`) as today,
- `defconfig/escape_room_node.defconfig` enables `HQ_ENTITY`, `HQ_ENTITY_BLOCKS`, `HQ_OUTPUT`, `HQ_ENTITY_CANOPEN`,
- keep `er_node.c` and the hand-written OD until TASK-643,
- test: node on the virtual bus, SDO command drives a pin, TPDO carries the input.

Definition of Done:
- build passes, `ctest -L escape_room` passes, profiles gate passes.

---

# ER-06 — Gateway component

## [x] TASK-636 — Move the gateway bridge into a component

Requirements:
- `git mv` `examples/escape_room/er_gateway.c/.h` and `er_proto.c/.h` to `src/integrations/hq_can_gateway/` (symbol `HQ_CAN_GATEWAY`, depends on `HQ_CAN`, `HQ_CANOPEN`); no behaviour change,
- register the component; `examples/escape_room/CMakeLists.txt` links it; `defconfig/escape_room_gateway.defconfig` enables it,
- `tests/escape_room/escape_room_test.c` passes unchanged.

Definition of Done:
- build passes, `ctest -L escape_room` passes, deps, profiles and tools gates pass.

## [x] TASK-637 — SDO client and node identification

Requirements:
- enable the SDO client in `src/fieldbus/hq_canopen/include/CO_driver_target.h` behind Kconfig `HQ_CANOPEN_SDO_CLIENT` (selected by `HQ_CAN_GATEWAY`),
- `hq_can_gateway`: on a node boot-up read `0x1018` (4 sub-objects) without blocking the step loop (state machine per node, timeout, retry),
- node record: node id, product code, revision, serial, `device_id` = `<prefix>-<serial hex>`,
- tests: identification of two nodes; timeout path.

Definition of Done:
- build passes, `ctest` passes, profiles gate passes.

## [x] TASK-638 — Generated decode tables for the gateway

Requirements:
- `generate.py --gateway-table <file>` for a list of device contracts: per product code the TPDO layout (entity, field, type, offset), command and parameter object indices, and `META_ENTITIES_JSON`,
- `hq_can_gateway` decodes a TPDO into typed values through the table,
- tests: generator (pytest) and decode (C, `er_multi_io` and `er_rfid_node`).

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-639 — Publish CAN nodes as child devices

Requirements:
- after identification: `hq_integration_add_child()` with identity and meta; `set_child_online()` from the CANopen heartbeat and the node timeout; state document and events (event record `seq` change) through the child calls,
- unknown product code: child with empty entities and `"unsupported": true` in the meta,
- NMT start as today,
- tests with the stub integration.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-640 — Child commands over SDO

Requirements:
- `on_child_command`: resolve device and wire name through the decode table; encode params; SDO write; the command result is the SDO outcome (abort code → `code`), published when the transfer ends,
- `configure` writes the parameter object,
- one transfer per node at a time, queue depth `HQ_CAN_GATEWAY_CMD_QUEUE` (Kconfig, default 4); overflow → result `busy`,
- tests: success, abort, timeout, busy.

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-641 — Heartbeat forwarding and game-active propagation

Requirements:
- the gateway forwards the CAN game-master heartbeat only while the controller heartbeat (from `hq_integration_on_controller_heartbeat()`) is younger than `gm_timeout_ms`; `gm_timeout_ms = 0` keeps today's "gateway is the game master" behaviour,
- device-level command `game` (`active: bool`) on the gateway writes `0x2001` on every node and sets its own entity device,
- tests: forwarded, stopped after timeout, node enters fail-safe.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-642 — Gateway with its own entities on `hq_nodered`

Requirements:
- `examples/escape_room/escape_room_gateway.c`: thin main; `er_device` with contract `er_gateway` over `hq_entity_mqtt`, plus `hq_can_gateway`; `defconfig/escape_room_gateway.defconfig` switches to `HQ_INTEGRATION_NODERED` and enables the entity components,
- add an RFID fake driver for POSIX driven by stdin or an environment variable,
- broker test: gateway and two POSIX nodes on the virtual bus publish three devices with `meta`, `availability`, `state`.

Definition of Done:
- build passes, `ctest` passes, profiles gate passes, broker gate run or NOT RUN.

## [x] TASK-643 — Remove the puzzle-specific path

Requirements:
- delete `examples/escape_room/er_node.c/.h`, `examples/escape_room/canopen/OD.c/.h`, the `puzzle/node<N>` topic code in `hq_can_gateway`, and the status/command PDO definitions in `er_proto`,
- port every case of `tests/escape_room/escape_room_test.c` to the entity path (state reaches MQTT, command changes the node, heartbeat loss → fail-safe, inactive node never times out, heartbeat only with a game master, silent node offline); none is dropped,
- remove the three `puzzle_*` channels from `contracts/mqtt.asyncapi.yaml` and `REQUIRED_ADDRESSES` in `tools/codegen/asyncapi.py`; bump `info.version`,
- rewrite `examples/escape_room/README.md`.

Definition of Done:
- build passes, `ctest` passes, all gates pass.

---

# ER-07 — ESP builds and product hook

## [x] TASK-644 — Targets per profile in the profile gate

Requirements:
- `scripts/check_profiles.sh`: a defconfig may carry a comment line `# hq-idf-targets: esp32 esp32s3 esp32c6`; an ESP profile is built once per listed target (default: `IDF_TARGET` or `esp32`), each with its own build directory,
- document in `scripts/README.md`,
- test in `tests/tools/` for the parsing function (extract it so it can be sourced).

Definition of Done:
- profiles gate passes without `IDF_PATH` (ESP reported skipped), tools gate passes.

## [x] TASK-645 — Product hook for ESP-IDF builds

Requirements:
- create `cmake/hq_product_esp.cmake`: one include for a product ESP-IDF project that runs the configuration with `HQ_PRODUCT_DIR`, loads the registry and returns the component directories (platform and product) for `EXTRA_COMPONENT_DIRS`,
- `examples/esp/external_consumer_demo/CMakeLists.txt` uses it,
- `docs/PRODUCT_EXTENSION.md` §2 updated; `docs/ARCHITECTURE_BACKLOG.md` F-32 removed,
- `tests/tools/test_product_extension.py`: ESP case, skipped without `IDF_PATH`.

Definition of Done:
- build passes, tools and profiles gates pass.

## [x] TASK-646 — ESP project: CAN node

Requirements:
- create `examples/escape_room/esp/node/` (ESP-IDF project, `sdkconfig.defaults`, partitions) building `er_device` with `hq_entity_canopen`; serial from the base MAC; pins from Kconfig,
- create `defconfig/escape_room_node_esp.defconfig` with `# hq-idf-targets: esp32 esp32s3 esp32c6`,
- `docs/ARCHITECTURE.md` profile table.

Definition of Done:
- profiles gate passes; with `IDF_PATH` the three targets build, otherwise reported skipped.

## [x] TASK-647 — ESP project: Wi-Fi node

Requirements:
- create `examples/escape_room/esp/mqtt_node/` and `defconfig/escape_room_node_mqtt_esp.defconfig` (targets esp32, esp32s3, esp32c6): `er_device` over `hq_entity_mqtt` and `hq_nodered`, Wi-Fi credentials and broker from stored configuration (`hq_cmd`), `device_id` from the base MAC.

Definition of Done:
- profiles gate passes; ESP builds pass or are reported skipped.

## [x] TASK-648 — ESP project: gateway

Requirements:
- create `examples/escape_room/esp/gateway/` and `defconfig/escape_room_gateway_esp.defconfig` (targets esp32, esp32s3), uplink `HQ_NET_WIFI`,
- add `tests/config_negative/` case: gateway profile with `HQ_NET_ETH` only still configures (skeleton) — or, if it cannot, document why in the defconfig comment,
- `docs/ARCHITECTURE_BACKLOG.md`: remove F-12.

Definition of Done:
- profiles gate passes; ESP builds pass or are reported skipped.

## [x] TASK-649 — Bench checklist

Requirements:
- create `docs/tests/ESCAPE_ROOM_BENCH_CHECKLIST.md`: flashing the three images, CAN wiring, discovery in the broker, command, heartbeat loss; marked as a human follow-up,
- no code.

Definition of Done:
- file exists and is linked from `examples/escape_room/README.md`.

---

# ER-13 — Review fixes (before ER-08)

Source: review of `a1afd45..HEAD` on 2026-12-28. Every task below fixes one
finding of that review. ER-08 must not start before this package is done: the
Node-RED nodes are built on the behaviour fixed here.

Decisions for this package. R1–R4 were confirmed by the owner on 2026-12-28
(R1 as amended by the owner); R5–R8 are proposed by the architect and the owner
may change them before the task that implements them starts:

| Id | Decision |
| --- | --- |
| R1 | Fail-safe is a latch. It is cleared by the device command `reset`, or by the application watchdog when the controller heartbeat returns while the game is still active. Clearing the latch does not move any output: outputs stay in their fail-safe positions until the next command, and the game-active flag is not changed. Same rule on CAN and on MQTT. |
| R2 | While the latch is set, commands that drive an output (`set`, `pulse`) are rejected with code `failsafe`. `configure` stays allowed and a changed `failsafe` parameter is applied immediately. |
| R3 | `game` (`active: bool`) and `reset` are implicit device-level commands of every device, like `configure`. The game is active only after `game {active:true}`; a heartbeat alone never makes it active. |
| R4 | CANopen identity: product code = first 8 hex digits of SHA-256 of the contract id, revision = `contract_rev` (as `docs/ESCAPE_ROOM_POC.md` §6.3). |
| R5 | The node id of a CAN node is set at run time (stored value, Kconfig default), never generated into the object dictionary. |
| R6 | The RFID uid travels on CAN as raw bytes (length + up to 7 bytes) and as a lowercase hex string on MQTT. |
| R7 | Every command gets a result on `/res`, including unknown commands and commands that never complete. `code` is always a string. |
| R8 | The escape-room gateway forwards the CAN game-master heartbeat only while the controller heartbeat is fresh, by default (3000 ms). `0` stays available as an explicit choice. |

Common rule for this package: a fixed bug gets a test that fails before the
fix and passes after it.

## [x] TASK-671 — Run the escape-room and Node-RED test suites in their own profiles

The profile gate builds `posix_nodered` and the escape-room profiles but runs no
test in them, so `hq_nodered_tests` fails in its own profile unnoticed.

Requirements:
- `tests/hq_nodered/nodered_integration_test.c`: `test_command_corr_id_longer_than_half_a_message_is_accepted` sizes `corr_id` from `CONFIG_MQTT_APP_MESSAGE_MAX_LEN` instead of a fixed 800,
- `scripts/check_profiles.sh`: for `posix_nodered.defconfig`, `escape_room_gateway.defconfig`, `escape_room_node.defconfig` and `escape_room_node_mqtt.defconfig` configure with `-DHQ_BUILD_TESTS=ON` and run `ctest -L "unit|escape_room|nodered|domain"` (labels that exist in that build); a failing test fails the profile,
- the list of profiles with tests is one variable at the top of the script, documented in `scripts/README.md`.

Definition of Done:
- profiles gate passes and its output shows the tests of the four profiles,
- build passes, `ctest` passes.

## [x] TASK-672 — Test that the object dictionary and the gateway table agree

Requirements:
- `tests/tools/test_codegen.py`: for every contract in `contracts/devices/` that has a CANopen mapping, generate the OD (`--canopen-od`) and the gateway table (`--gateway-table`) and assert that every TPDO (COB-ID base, mapped objects, offsets, sizes), every command object and every parameter object agree,
- a deliberately changed mapping in one generator (monkeypatch) makes the test fail.

Definition of Done:
- tools gate passes.

## [x] TASK-673 — CAN node id at run time

Decision R5. The generator writes `cob_id + node_id` into the OD, which turns off
the run-time node id of CANopenNode, and the ESP node always uses node id 1.

Requirements:
- `tools/codegen/canopen_od.py`: TPDO and RPDO COB-IDs are written as the base value (CANopenNode adds the node id at run time); remove `--canopen-node-id` and the `HQ_CONTRACT_<ID>_CANOPEN_NODE_ID` constant, or keep the constant only as the documented default,
- `examples/escape_room/esp/node/`: node id from stored configuration (`hq_cmd` key, range 1..31), default from Kconfig `ER_NODE_ID` (default 1); printed at boot,
- `examples/escape_room/escape_room_node.c`: node id from `ER_NODE_ID` as today; remove the second OD build for the second POSIX node from `examples/escape_room/CMakeLists.txt`,
- test on the virtual bus: two nodes built from the same OD with node ids 1 and 2 are both identified by the gateway and their TPDOs are decoded to the right child.

Definition of Done:
- build passes, `ctest -L escape_room` passes, tools gate passes; ESP node builds or is reported skipped.

## [x] TASK-674 — Extra TPDO COB-IDs in the contract and one COB-ID validator

The extra TPDO bases are written by hand in four CMake files and are not covered
by `contract_rev`; the two generators validate COB-IDs differently.

Requirements:
- `contracts/devices/schema.json` and `tools/codegen/canopen_map.py`: optional `canopen.extra_tpdo_cob_ids` (list of bases); included in `contract_rev`,
- move the bases of `er_multi_io` (and any other device that needs them) into the contract; delete `--canopen-extra-cob-id` and every hand-written list in `examples/escape_room/CMakeLists.txt`, `examples/escape_room/esp/node/main/CMakeLists.txt`, `examples/escape_room/esp/gateway/main/CMakeLists.txt`,
- one function in `tools/codegen/canopen_map.py` validates a base, used by both `canopen_od.py` and `gateway_table.py`: rejects `0x000`, `0x080`–`0x0FF` (SYNC/EMCY), `0x580`–`0x67F` (SDO), `0x700`–`0x7FF` (heartbeat, LSS), bases that are not node-aligned, and duplicates,
- tests: every rejected range; both generators give the same error for the same input.

Definition of Done:
- tools and contracts gates pass, build passes.

## [x] TASK-675 — Value ranges fit the generated C types

Requirements:
- `tools/codegen/contract.py` and `entity_type.py`: for `uint` reject `default`, `min`, `max` outside 0..4294967295 or not integral; for `int` outside the int32 range or not integral; `min`/`max` of a float must be finite,
- tests: `default: 4294967296`, `min: -5`, `max: 1.5` on `uint`, int32 overflow, all rejected with a message naming the field.

Definition of Done:
- tools and contracts gates pass.

## [x] TASK-676 — CANopen identity: product code from the contract id

Decision R4. Today the product code is `contract_rev`, so every contract edit
makes older gateways report the node as unsupported.

Requirements:
- `tools/codegen/canopen_map.py`, `canopen_od.py`, `gateway_table.py`: default product code = first 8 hex digits of SHA-256 of the contract id; revision (`0x1018:3`) = `contract_rev`; `canopen.product_code` in the contract still overrides,
- `src/integrations/hq_can_gateway/`: a node whose product code is known but whose revision differs is published as a child with its meta and `"revision_mismatch": true`, its TPDOs are not decoded and its commands are answered with code `revision_mismatch`; an unknown product code keeps today's `"unsupported": true`,
- `docs/CAN.md` updated,
- tests: generator (product code independent of contract content); gateway (matching revision, mismatching revision, unknown product).

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-677 — TPDO event timer

`docs/ESCAPE_ROOM_POC.md` §6.3 asks for TPDOs on change and on an event timer;
the generator writes `eventTimer = 0`.

Requirements:
- optional `canopen.tpdo_event_timer_ms` in the device schema (default 1000, 0 = off, max 65535), written to every TPDO; inhibit time stays 0,
- included in `contract_rev`; `docs/CAN.md` updated,
- tests: default value in the generated OD; 0 accepted; out of range rejected; on the virtual bus an unchanged node repeats its TPDO.

Definition of Done:
- build passes, tools gate passes, `ctest -L escape_room` passes.

## [x] TASK-678 — Validate profile aliases completely

Requirements:
- `tools/codegen/catalog.py`: an alias is checked against the command it maps to: every fixed parameter value has the declared type and lies in its range or enum, and every required parameter is either fixed by the alias or listed as supplied by the caller (`from_caller: [ms]`),
- fix `contracts/entities/profiles.yaml`: `light.pulse` declares `ms` as supplied by the caller; remove the duplicated `turn_on`/`turn_off` aliases of `light` or document why both exist,
- tests: wrong type, out of range, missing required parameter.

Definition of Done:
- tools and contracts gates pass.

## [x] TASK-679 — Implicit device commands `game` and `reset`

Decision R3. Today only the gateway has a `game` command and there is no way to
clear a fail-safe on purpose.

Requirements:
- `tools/codegen/contract.py`: every device implicitly has `game` (`active`: bool, required) and `reset` (no params), next to `configure`; a contract that declares either is rejected,
- `tools/codegen/canopen_map.py`: `game` maps to `0x2001`, `reset` to a new object `0x2003` (write-only, any value triggers); generated OD and gateway table follow,
- `tools/codegen/cheader.py`, the catalogue and `contracts/mqtt.asyncapi.yaml` list the three implicit commands,
- remove the gateway-specific `game` declaration from `contracts/devices/er_gateway.yaml` if it exists there,
- `docs/CONTRACTS.md`, `docs/CAN.md` updated,
- tests: commands present in every generated header and in the catalogue; redeclaration rejected; `0x2003` in the OD.

Definition of Done:
- tools and contracts gates pass, build passes (callers of the old gateway `game` symbol updated).

## [x] TASK-680 — RFID uid as raw bytes on CAN

Decision R6. The uid is mapped as a 7-character string but the block writes hex
text, so a real 4-byte card (8 characters) is rejected with `ODR_DATA_LONG`.

Requirements:
- `contracts/entities/rfid_reader.yaml` and `tools/codegen/canopen_map.py`: on CAN the state field `uid` is a length byte plus 7 data bytes (one 8-byte TPDO entry); on MQTT it stays a lowercase hex string,
- `src/integrations/hq_entity_canopen/`: hex string in the entity state ↔ length + bytes in the OD,
- `src/integrations/hq_can_gateway/`: bytes from the TPDO ↔ hex string in the child state and in `tag_detected` data,
- `src/domain/hq_entity_blocks/hq_entity_blocks.c`: a different uid read without a "not present" poll in between ends the old presentation (`tag_removed`) and emits a new `tag_detected`,
- tests: 4-byte and 7-byte uids end to end on the virtual bus (node block → OD → TPDO → gateway → child state and event); card swap; a 10-byte uid is rejected and counted, not truncated.

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-681 — Event FIFO on the CAN node

Events of a CAN node go through one record slot that the gateway polls; events
between two polls are lost, and the record holds 6 data bytes.

Requirements:
- `tools/codegen/canopen_map.py`: the event record becomes a FIFO object (Kconfig depth `HQ_ENTITY_CANOPEN_EVENT_FIFO`, default 8): sub-indices for the oldest record (`seq`, entity, event code, data length, up to 8 data bytes) and an acknowledge sub-index the gateway writes with the `seq` it has read; the device TPDO (the one carrying the fail-safe flag, or a new one if none exists) carries the `seq` of the newest event so the gateway reads on change instead of polling,
- `src/integrations/hq_entity_canopen/`: queue, acknowledge, overflow counter exposed in an object and in the state document as `events_lost`,
- tests: eight events in one step all delivered in order; overflow counted; acknowledge of a wrong `seq` ignored.

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-682 — Gateway reads the event FIFO

Requirements:
- `src/integrations/hq_can_gateway/er_gateway_child.c`: on a change of the newest event `seq` in the TPDO, read and acknowledge records until the FIFO is empty (one SDO transfer at a time, shared with commands), publish each as a child event with `event_id` = `<device_id>-<boot of node>-<seq>`,
- a node reboot (boot-up) resets the expected `seq`,
- remove the periodic event-record polling,
- tests: burst of events; node reboot in the middle; FIFO overflow reported in the child state.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-683 — `hq_entity` owns string and enum parameter values

`configure` stores a pointer to the caller's text; the MQTT adapter frees that
text, so a configured `failsafe` points at freed memory (confirmed with ASan).

Requirements:
- `src/domain/hq_entity/hq_entity.c`: an enum parameter is stored as its index (or as the pointer to the descriptor's static value string); a string parameter is copied into caller-supplied storage sized by a new `max_length` of the descriptor (generator default 32, contract may set `max_length`); a longer value is rejected with `invalid_param`,
- the same rule for string and enum state fields set through `hq_entity_set_string()`,
- `tools/codegen/cheader.py`: emit `max_length` and size the storage of the generated table,
- tests: configure an enum and a string from a buffer that is overwritten and freed right after the call; the stored value is unchanged; build the domain tests with `-fsanitize=address` when the compiler supports it (CMake option `HQ_SANITIZE`, off by default, on in the profile gate for `posix_core_only` if the runtime is available).

Definition of Done:
- build passes, `ctest -L domain` passes, tools gate passes.

## [x] TASK-684 — `hq_entity`: game, reset and the fail-safe latch

Decisions R1, R2, R3.

Requirements:
- `hq_entity_dispatch()` handles `game` (calls `hq_entity_set_game_active()`) and `reset` (clears the latch, calls a new `on_reset` hook of every entity, then reports the state),
- `hq_entity_clear_failsafe()` is no longer called by any transport adapter; the latch is cleared by `reset` or by the application (the watchdog of R1, see TASK-688); clearing it does not call any output hook,
- while the latch is set, a command whose descriptor is marked `drives_output` (new flag, set by the generator for `output.set` and `output.pulse`) is rejected with code `failsafe`,
- a `configure` of a parameter while latched calls `on_param_changed` and then the entity's `on_failsafe` hook again,
- tests: every rule above.

Definition of Done:
- build passes, `ctest -L domain` passes, tools gate passes.

## [x] TASK-685 — Output block: fail-safe with a running pulse, reset

Requirements:
- `src/domain/hq_entity_blocks/hq_entity_blocks.c`: on fail-safe with `failsafe: hold` while a pulse runs, the pulse is cancelled and the output returns to its state before the pulse (it does not stay energised); `on`/`off` as today,
- `on_reset`: output to logical off, pulse cancelled,
- tests: pulse + each of `off`, `on`, `hold`, each with `invert` false and true (six cases); reset after fail-safe.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-686 — `hq_output`: invert from the start, no HAL types in the domain

An output with `invert` true is energised from boot until the first `configure`,
because `hq_output_init` always gets `invert = false`.

Requirements:
- `src/io/hq_output/`: `hq_output_config_t.invert` is honoured by `hq_output_init()`, which drives the pin to logical off before returning; the API returns its own `hq_output_status_t` instead of `hal_status_t`, so `hq_entity_blocks` no longer sees HAL types,
- `src/domain/hq_entity_blocks/`: passes the stored `invert` parameter into the output configuration,
- tests: init with `invert` true leaves the pin at the inactive level; no HAL header is included, directly or through `hq_output.h`, by a domain component (`check_deps` plus a grep test in `tests/tools/test_check_deps.py`).

Definition of Done:
- build passes, `ctest` passes, deps gate passes.

## [x] TASK-687 — Reference devices store their parameters

`hq_entity_param_load()` is never called and no parameter store is attached,
so every configured parameter is lost at reboot.

Requirements:
- `examples/escape_room/er_device.c`: a parameter store over `hq_storage` (key `<entity>.<param>`, one file or one key-value namespace per device) is attached; `hq_entity_param_load()` runs after `hq_entity_init()` and before any output is initialised, so outputs start with the stored `invert` and `failsafe`,
- used by the POSIX CAN node, the POSIX MQTT node, the POSIX gateway and the three ESP projects,
- tests in `tests/escape_room/er_device_test.c`: configure `out1.failsafe=on` and `out1.invert=true`, destroy and re-create the device on the same storage, assert the stored values and the pin level right after init.

Definition of Done:
- build passes, `ctest -L escape_room` passes; ESP projects build or are reported skipped.

## [x] TASK-688 — One watchdog in the application, the same recovery on both transports

The MQTT adapter runs its own heartbeat timeout next to the application's
`hq_liveness`, and any new heartbeat sequence makes the game active (contradicts
R3). The CAN node needs a `0x2001` write before its latch can clear, so the two
transports recover differently (R1).

Requirements:
- `src/integrations/hq_entity_mqtt/`: remove `HQ_ENTITY_MQTT_HEARTBEAT_TIMEOUT_MS` and the adapter's own timeout; the controller heartbeat is passed to an application callback only; the game becomes active only through the `game` command (R3),
- `examples/escape_room/er_device.c`: the single watchdog is `hq_liveness`, fed by that callback (MQTT) or by the CAN game-master heartbeat (CAN); on timeout while the game is active it calls `hq_entity_enter_failsafe()`; when the heartbeat returns while the game is still active it calls `hq_entity_clear_failsafe()` (R1); the same code for both transports,
- `overflow_take`: report every overflow counter in the same step (no short-circuit),
- a command result that cannot be published (session down) is kept and published on the next step; the command is not executed again,
- replace `test_heartbeat_recovery_rearms_failsafe` with tests, run for the MQTT and the CAN node: a returning heartbeat while the game is active clears the latch and leaves the outputs in their fail-safe positions; a heartbeat while the game is not active changes nothing; `reset` clears the latch; a heartbeat never makes the game active; update `tests/tools/test_kconfig_symbols.py`.

Definition of Done:
- build passes, `ctest` passes, tools gate passes.

## [x] TASK-689 — `hq_entity_canopen`: validate commands in the SDO write

An SDO write to a command object is answered with success before the parameters
are validated, so the gateway reports `ok` for a command that was rejected.

Requirements:
- `src/integrations/hq_entity_canopen/hq_entity_canopen.c`: the trigger write validates the command and its parameters against the descriptor (required, range, enum, latch rule R2) and returns an SDO abort when it fails (`0x06090030` value range, `0x08000022` device state for `failsafe`, `0x08000020` otherwise); only a valid command is queued,
- `reset` (`0x2003`) is handled,
- tests: each abort; a valid command still executes in `step`.

Definition of Done:
- build passes, `ctest` passes.

## [x] TASK-690 — `hq_nodered`: a result for every command

Decision R7.

Requirements:
- `src/integrations/hq_nodered/nodered_integration.c`: an unhandled command or a command without a registered handler gets `/res` with `ok:false`, `code: "unknown_command"`,
- a deferred command that is not completed within `HQ_NODERED_DEFERRED_TIMEOUT_MS` (Kconfig, default 10000) gets `ok:false`, `code: "timeout"` and its memory is released; a late completion is ignored,
- tests for both; `tests/tools/test_kconfig_symbols.py` updated.

Definition of Done:
- build passes, `ctest` passes in `posix` and `posix_nodered`.

## [x] TASK-691 — `hq_nodered`: heartbeat handlers, event sequence, boot id

Requirements:
- `heartbeat_handlers[]` / `heartbeat_user_data[]` are read and written under the existing state lock; `hq_integration_off_controller_heartbeat()` returns only when no callback with that handler is running,
- `event_seq` and `published_states` are updated under the lock (or atomically),
- `boot_id` comes from an injected random source: `esp_random()` on ESP, `getrandom()` on POSIX, a fixed value in tests,
- tests: concurrent on/off of a heartbeat handler while heartbeats arrive (thread test, run 100 times); two threads publishing events never produce the same `seq`.

Definition of Done:
- build passes, `ctest` passes in `posix` and `posix_nodered`.

## [x] TASK-692 — Per-child command subscriptions and SUBACK results

The gateway subscribes to `hq/v1/<site>/+/cmd/+`, which a broker ACL limited to
the gateway and its children (§5.5) refuses; the refusal is not detected
because the SUBACK return code is never read.

Requirements:
- `src/connectivity/hq_mqtt/`: the SUBACK return code reaches the client; a refused persistent subscription is logged, kept in a `refused` state, retried on the next reconnect, and reported by a new `mqtt_app_subscription_state(topic)` call,
- `mqtt_app.c` `resubscribe_all`: a subscription whose SUBSCRIBE could not be sent stays pending and is retried (as `sync_persistent_subscriptions` does),
- `src/integrations/hq_nodered/`: one subscription `hq/v1/<site>/<child>/cmd/+` per child, added with the child and removed with it, instead of the site-wide wildcard; `hq_integration_status()` reports refused subscriptions,
- `defconfig/escape_room_gateway*.defconfig` and `posix_nodered.defconfig`: `HQ_MQTT_MAX_SUBSCRIPTIONS` large enough for own commands, heartbeat and `HQ_INTEGRATION_CHILDREN_MAX` children,
- broker test with an ACL file that allows only the gateway and child prefixes: child commands arrive; a refused topic is reported.

Definition of Done:
- build passes, `ctest` passes, broker gate run or NOT RUN, profiles gate passes.

## [x] TASK-693 — `hq_nodered`: child removal on a dying link, non-blocking retry timer

Both findings were plausible but not reproduced; verify first.

Requirements:
- write a test that removes a child while the session is dropping (publish accepted by `mqtt_app_publish()` but discarded by the poll thread); if the retained topics of the child survive, keep the removal tombstone until the clears were sent on a connected session (PUBACK for QoS 1, or re-send on the next connect),
- check whether the 20 ms retry timer can wait on the pump lock while a user command handler runs on the MQTT task; if it can, make the timer only signal and do the work outside the timer daemon,
- if a finding cannot be reproduced, document it in `src/integrations/hq_nodered/README.md` and close the task with that note.

Definition of Done:
- build passes, `ctest` passes; the outcome of both checks is stated in the commit message.

## [x] TASK-694 — Gateway: bounded node table and memory that fits an ESP32

The ESP gateway overflows DRAM by about 203 KB: 32 node slots with 4 KB of state
each, 32 SDO clients, a 4 KB document on the stack of a 3584-byte task, and
cmock linked into the image.

Requirements:
- Kconfig `HQ_CAN_GATEWAY_MAX_NODES` (default 8, at most `HQ_INTEGRATION_CHILDREN_MAX`); the node table has that many slots plus a node-id → slot map; `ER_GATEWAY_MAX_NODES` and other unused bounds are removed,
- Kconfig `HQ_CAN_GATEWAY_CHILD_STATE_MAX` (default 1024) for the child state document; the document is built in one static scratch buffer owned by the step task, not on the stack,
- `examples/escape_room/esp/gateway/`: the gateway runs in its own task with a Kconfig stack size; cmock and other test-only components are not part of the image,
- `examples/escape_room/esp/gateway/CMakeLists.txt` and `esp/mqtt_node/CMakeLists.txt`: create the codegen output directory (`file(MAKE_DIRECTORY ...)`) as the node project does,
- `docs/ARCHITECTURE.md` image size table: add the three escape-room images with `idf.py size` totals (or "not measured" when ESP-IDF is unavailable),
- host test: the table holds `HQ_CAN_GATEWAY_MAX_NODES` nodes with node ids spread over 1..31.

Definition of Done:
- build passes, `ctest -L escape_room` passes; with `IDF_PATH` the gateway links for esp32 and esp32s3 from a clean build directory, otherwise reported skipped.

## [x] TASK-695 — Gateway: node over capacity

Requirements:
- a node that does not get a slot (table full or `hq_integration_add_child()` refused) is logged once, listed in the gateway state document as `rejected_nodes: [<node id>, ...]`, and not retried every step; it is retried when a slot frees up,
- no command queue work is done for a rejected node,
- test: nine nodes with a capacity of eight.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-696 — Gateway: identify nodes that are already running

A node is identified only from its boot-up frame and a failed identification
is final, so nodes that run before the gateway starts never appear.

Requirements:
- `src/integrations/hq_can_gateway/er_gateway.c`: any heartbeat from a node in state idle or failed starts identification; a failed identification is retried with back-off (1 s, 2 s, 4 s, capped at 30 s),
- tests: gateway started after two operational nodes; identification timeout retried and then succeeding; a node that never answers keeps being retried at the capped rate.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-697 — Restore the escape-room tests dropped in TASK-643

TASK-643 required every case to be ported; 11 of 17 were removed.

Requirements:
- port to the entity path, in `tests/escape_room/`: `test_bootup_identifies_two_nodes`, `test_identification_timeout_is_retried_then_failed` (adapted to the back-off of TASK-696), `test_clock_wrap_gives_no_false_offline`, `test_failed_publish_is_retried_with_online_and_events`, `test_commands_are_applied_in_order_across_steps`, `test_unknown_or_foreign_messages_are_ignored`, `test_node_boots_preoperational_and_waits_for_nmt_start`, `test_sdo_reads_and_writes_a_node_parameter`, `test_protocol_round_trip`; cases already covered by a test added later are not duplicated, the covering test is named in a comment of the commit message,
- `test_fail_secure_keeps_the_lock_closed` becomes "output with `failsafe: hold` keeps its state"; `test_topic_parsing_is_strict` becomes a strict-topic test of the child command path.

Definition of Done:
- build passes, `ctest -L escape_room` passes; the test count of `escape_room_tests` and the new suites is stated in the commit message.

## [x] TASK-698 — Gateway: locking between the integration task and the step task

Requirements:
- replace the `try_lock` paths in `src/integrations/hq_can_gateway/er_gateway_command.c` that turn a held lock into `busy` or `rejected`: the integration task pushes commands into a per-node single-producer queue (or takes a blocking mutex for a bounded, short section); `busy` means only "queue full",
- `ident_state` read outside the step task is atomic,
- a frame pushed by the CAN callback after `child_reset` is discarded by a generation counter, so it never reaches the next identity on that node id,
- tests: a command arriving while the step task holds the lock is queued, not refused (thread test, run 100 times); stale frame after reset ignored.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-699 — Gateway: string result codes for SDO outcomes

Decision R7. The SDO abort is sent as a number and `hq_nodered` keeps only
string codes, so Node-RED cannot tell a timeout from an abort.

Requirements:
- `src/integrations/hq_can_gateway/er_gateway_command.c`: result `code` is one of `timeout`, `busy`, `unknown_command`, `revision_mismatch`, `failsafe` (abort `0x08000022`), `invalid_param` (abort `0x06090030`), `sdo_abort` (any other); the numeric abort goes into the response as `"abort": "0x........"`,
- the list of codes is documented in `docs/CONTRACTS.md` next to `command_result_payload`,
- tests: every code.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-700 — Gateway ends the game when the controller is lost, by default

Decision R8. Both escape-room gateway builds default to `gm_timeout_ms = 0`, so
losing Node-RED never reaches the CAN nodes' fail-safe (owner decision in §5.4).

Requirements:
- `examples/escape_room/esp/gateway/sdkconfig.defaults` and `Kconfig.projbuild`: `ER_GATEWAY_GM_TIMEOUT_MS` default 3000,
- `examples/escape_room/escape_room_gateway.c`: `ER_GM_TIMEOUT_MS` default 3000; `0` still selects "gateway is the game master" and logs a warning at start,
- `examples/escape_room/README.md` and `docs/tests/ESCAPE_ROOM_BENCH_CHECKLIST.md`: remove the manual step that changes the value; section 7 of the checklist runs with the defaults,
- test: a gateway created with the default configuration stops forwarding the CAN heartbeat when the controller heartbeat stops, and a CAN node reaches fail-safe.

Definition of Done:
- build passes, `ctest -L escape_room` passes.

## [x] TASK-701 — ESP pin defaults per target

The default pins exist only on esp32; on esp32s3 and esp32c6 some do not exist
or are flash/USB pins.

Requirements:
- `examples/escape_room/esp/{node,mqtt_node,gateway}/`: `sdkconfig.defaults.esp32`, `sdkconfig.defaults.esp32s3`, `sdkconfig.defaults.esp32c6` (ESP-IDF target-specific defaults) with pins that exist and are not strapping, flash, PSRAM or USB pins on that target; the same for the TWAI pins,
- a pytest in `tests/tools/` checks every target defaults file against a list of forbidden pins per target kept in the test,
- the pin table per target in `examples/escape_room/README.md`.

Definition of Done:
- tools gate passes; ESP projects build for every listed target or are reported skipped.

## [x] TASK-702 — Profile gate builds the escape-room ESP projects

`check_profiles.sh` builds the root ESP project with each defconfig, not the
projects in `examples/escape_room/esp/`, so their link and configure failures
were never seen.

Requirements:
- `scripts/check_profiles.sh`: when `IDF_PATH` is set, build `examples/escape_room/esp/node`, `mqtt_node` and `gateway` from a clean build directory for every target in the `# hq-idf-targets` line of their defconfig; a failure fails the gate; without `IDF_PATH` each is reported skipped,
- print the `idf.py size` total of each image,
- `scripts/README.md` updated.

Definition of Done:
- profiles gate passes; the run with `IDF_PATH` set is reported with its result, or stated as not run.

## [x] TASK-703 — Documentation and leftovers of the review

Requirements:
- `docs/CONTRACTS.md`: remove "the `canopen` section is not part of the format yet"; document the `canopen` section, the implicit `configure`, `game` and `reset` commands, the result codes, and every option of `generate.py` (§5.1); remove the `TASK-653` reference,
- `contracts/devices/puzzle_rfid.yaml`: remove the stale comment pointing to `hq_platform-can-tasks.md`; decide whether the duplicated device-level puzzle commands are still needed by `examples/common/contract_demo.c` and remove them if not,
- `src/integrations/hq_nodered/README.md`: the connect order (pending child removals first, then meta, availability, state),
- `docs/ESCAPE_ROOM_POC.md`: record decisions R1–R8 in §10, update §5.3, §5.4 and §6.3 (latch, implicit commands, product code, run-time node id, raw uid, event FIFO),
- `docs/CAN.md`: per-item allocation of command and parameter objects recorded as a decision,
- grep the tree for `TASK-[0-9]` outside `TASKS.md` and remove every occurrence in code, comments and docs.

Definition of Done:
- contracts and tools gates pass; `grep -rn "TASK-[0-9]" --exclude=TASKS.md --exclude-dir=.git .` finds nothing.

---

# ER-14 — Platform cleanup

## [ ] TASK-704 — `osal_timer`: synchronous delete without the metadata pool

`osal_timer_delete()` on ESP is already synchronous. It queues `xTimerDelete()`, then an acknowledgment with `xTimerPendFunctionCall()` behind it, and waits for that acknowledgment. The timer service task runs every callback and every command in FIFO order. Once the acknowledgment has run, the delete is processed and no callback of the timer is running or pending. The timer's data can be freed when the call returns.

`common/osal_timer_meta.{c,h}` exists for cases that are caller errors, which the current contract in `osal_timer.h` promises to handle gracefully:
- two tasks deleting the same timer at once (the CLOSING/QUEUED states, takeover, `resolve()`),
- an id used after its delete (`OSAL_ERR_INVALID_ID`),
- the allocator reusing a handle address while someone still holds the old id.

It brings a pool of 16 slots, generations, four slot states, about 350 lines of code, and a limit on the number of timers. No user needs those cases: `hq_nodered`, `tb_rpc` and `tb_attributes` delete each timer from one place only.

Requirements:
- `src/core/hq_osal/include/osal_timer.h`:
  - new contract: one owner deletes a timer, the id is invalid once `osal_timer_delete()` returns, and a concurrent `delete`/`start`/`stop`/`reset` of the same id from another task during the delete is a caller error (undefined; a debug-build assert where cheap),
  - drop the promises about concurrent deleters and `OSAL_ERR_INVALID_ID` for a stale id,
  - keep these:
    - `OSAL_SUCCESS` means the delete is complete,
    - a callback of the timer or a caller before the scheduler is rejected with `OSAL_TIMER_ERR_INTERNAL` and the timer stays usable,
    - a delete command that cannot be queued returns an error and the timer stays usable,
    - `osal_timer_delete_can_complete()`,
- `src/core/hq_osal/esp/osal_timer_impl.c`:
  - one OSAL struct per timer (callback, context, FreeRTOS handle), on the heap or in the caller's `stack_pointer` buffer, named by `pvTimerID`,
  - the callback reads it directly,
  - delete steps:
    1. check the calling context,
    2. `xTimerDelete(handle, timeout)`, returning an error on failure,
    3. `xTimerPendFunctionCall(ack, &done, portMAX_DELAY)` with a static binary semaphore on the caller's stack, retried in a loop so a queued delete is always acknowledged,
    4. wait for `done`,
    5. free the struct if it is on the heap,
  - `osal_timer_get_context()`/`osal_timer_set_context()` work on the struct,
- remove `src/core/hq_osal/common/osal_timer_meta.{c,h}`, their CMake entries and the POSIX lock hooks in `src/core/hq_osal/posix/osal_timer_impl.c`; the POSIX backend is otherwise unchanged (it joins its thread),
- tests:
  - remove `tests/osal/meta/`,
  - `tests/osal/esp/osal_timer_esp_test.c` with the FreeRTOS mock:
    - a running callback finishes before delete returns,
    - a callback pending before the delete never runs after it,
    - a context freed right after delete is never read (ASan),
    - delete from a callback and before the scheduler is rejected and the timer stays usable,
    - a failed `xTimerDelete()` leaves the timer usable,
    - a static-buffer timer can reuse its buffer after delete,
    - more than 16 timers can exist at once,
  - the mock keeps commands and callbacks in one FIFO order (the property the design rests on),
- `hq_nodered`, `tb_rpc`, `tb_attributes`: check that none of them relies on a removed promise, and adjust comments that cite it (for example the retry-timer comment in `nodered_integration.c`),
- `docs/ARCHITECTURE.md` (OSAL section): the new delete contract in two or three sentences.

Definition of Done:
- build passes,
- `ctest` passes,
- tools and deps gates pass,
- profiles gate with `IDF_PATH` passes, or is reported as not run,
- ESP32 static DRAM of the escape-room gateway reported before and after (the 16-slot pool is gone),
- `grep -rn osal_timer_meta src tests` finds nothing.

---

# ER-08 — Node-RED package

## [ ] TASK-650 — Package skeleton

Requirements:
- create `nodered/package.json` (name `node-red-contrib-hq`, `node-red` section, scripts `test`, `lint`), `nodered/README.md`, ESLint config, mocha with `node-red-node-test-helper`, one placeholder test,
- plain JavaScript, no build step,
- add a job to `.github/workflows/build.yml` running `npm ci` and `npm test` in `nodered/`.

Definition of Done:
- nodered gate passes.

## [ ] TASK-651 — Prototype: edit dialog filled from the runtime

Proves `docs/ESCAPE_ROOM_POC.md` §7.1 before anything is built on it.

Requirements:
- `nodered/nodes/hq-command.js` / `.html`: a minimal node whose dialog loads two dependent dropdowns from `RED.httpAdmin` endpoints served by the runtime with hard-coded data,
- test with the helper: the endpoint answers; the node loads,
- write the outcome and any limit found in `nodered/docs/PROTOTYPE.md`. If the approach fails, stop and report; do not continue with TASK-652+.

Definition of Done:
- nodered gate passes, `nodered/docs/PROTOTYPE.md` exists.

## [ ] TASK-652 — `hq-site` config node: broker and live view

Requirements:
- `nodered/nodes/hq-site.js` / `.html`: broker URL, credentials, `site_id`, `room_id`; connects with `mqtt`; subscribes to `meta`, `availability`, `state`, `event`, `cmd/+/res` of the site; keeps the live view (per device: meta, online, state, last contact, `via`, `unsupported`, `revision_mismatch`, `events_lost`, `rejected_nodes` of a gateway) in memory,
- `nodered/lib/payloads.js`: validation of every payload against JSON Schemas exported from the AsyncAPI contract (add `generate.py --payload-schemas <dir>` if needed); invalid payloads are counted and dropped,
- the Node-RED broker user needs read access to `hq/v1/<site>/#` and write access to `hq/v1/<site>/+/cmd/#` and the room heartbeat; document this next to the ACL of `docs/ESCAPE_ROOM_POC.md` §5.5,
- tests with an in-process broker (`aedes`).

Definition of Done:
- nodered gate passes; tools gate passes if the generator changed.

## [ ] TASK-653 — Catalogue loader

Requirements:
- `nodered/lib/catalog.js`: loads every `*.json` catalogue from a configured directory, validates against `contracts/catalog.schema.json`, merges, reloads on file change without a restart,
- the package ships the platform catalogue generated by `generate.py --catalog` (npm `prepare` script),
- the catalogue includes the implicit device commands `configure`, `game`, `reset`; the nodes never offer them as entity commands,
- admin endpoint `GET /hq/catalog`,
- tests: load, reject invalid, hot reload.

Definition of Done:
- nodered gate passes.

## [ ] TASK-654 — Registry

Requirements:
- `nodered/lib/registry.js`: JSON file in the Node-RED user directory, atomic write (temp file + rename), schema version field; entry = `device_id`, role, `device_type`, `contract_rev`, `fw_version`, accepted at, per entity `{name, profile, params}`,
- operations: accept, set role (unique), set entity profile, remove (also clears the device's retained topics; for a child of a gateway the gateway republishes it while the node is on the bus, so removal of a child only drops the registry entry and hides it), "changed" flag when `contract_rev` or `fw_version` differs from the entry or the device reports `revision_mismatch`,
- admin endpoints `GET /hq/devices` (discovered + accepted + online), `POST /hq/devices/:id/accept`, `PATCH /hq/devices/:id`, `DELETE /hq/devices/:id`, `GET /hq/roles`; permissions `hq.read` / `hq.write`,
- tests: every operation, survival of a restart, corrupt file handled.

Definition of Done:
- nodered gate passes.

## [ ] TASK-655 — Devices sidebar tab

Requirements:
- editor sidebar tab (in `nodered/nodes/hq-site.html` or a plugin file): lists discovered and accepted devices with status; accept with role; choose a profile per input/output and its `failsafe`; remove; "changed", "unsupported" and "revision mismatch" warnings; fail-safe latch state with a `reset` button per device; gateway capacity warnings (`rejected_nodes`),
- uses only the admin endpoints of TASK-654 (add `POST /hq/devices/:id/reset` there if needed).

Definition of Done:
- nodered gate passes, lint passes; manual check steps listed in `nodered/README.md`.

## [ ] TASK-656 — `hq-event` node

Requirements:
- `nodered/nodes/hq-event.js` / `.html`: dialog selects role → entity → event (through the entity's profile aliases); emits `msg.payload` = event data, `msg.hq` = `{role, device_id, entity, event, ts, event_id}`,
- duplicates by `event_id` are dropped (window of 64 per device),
- tests: emits; alias mapping (`contact.opened`); duplicate dropped; a role without a device emits nothing and shows a status; `tag_detected` from a CAN child carries the hex uid.

Definition of Done:
- nodered gate passes.

## [ ] TASK-657 — `hq-state` node

Requirements:
- `nodered/nodes/hq-state.js` / `.html`: role → entity → field; mode "on change" (output only) or "query" (input triggers, output carries the current value, `online` and the device `failsafe` flag),
- tests for both modes and for an offline device.

Definition of Done:
- nodered gate passes.

## [ ] TASK-658 — `hq-command` node

Requirements:
- replace the prototype: role → entity → command (profile aliases) with a parameter form built from the catalogue; parameters may come from `msg.payload`; validation before sending,
- sends `command_payload` with fresh `command_id`, `corr_id`, `expires_at` = now + timeout; waits for `/res`; output 1 on `ok:true`, output 2 on `ok:false`, timeout or offline device, with `msg.error = {code, message, abort?}` where `code` is one of the result codes of `docs/CONTRACTS.md` (`unknown_command`, `invalid_param`, `failsafe`, `busy`, `timeout`, `expired`, `malformed`, `revision_mismatch`, `sdo_abort`, `rejected`) or `no_response` / `offline` produced by the node itself,
- tests: success, rejected with each code class, timeout, invalid params not sent, command to a latched device gives `failsafe`.

Definition of Done:
- nodered gate passes.

## [ ] TASK-659 — Parameter write-back

Requirements:
- `hq-site`: when a profile or parameter is set in the registry, send `configure` for each parameter; when a device comes online and its reported `params` (stored on the device since TASK-687) differ from the registry, send the differing ones again and log it,
- failures are visible in the sidebar status of the device,
- tests: on assignment; on reconnect with different values; no write when equal; a device that keeps its values across a reboot gets no write.

Definition of Done:
- nodered gate passes.

---

# ER-09 — Game node and reference scenario

## [ ] TASK-660 — `hq-game` node: state machine, timer, heartbeat

Requirements:
- `nodered/nodes/hq-game.js` / `.html`: states `idle`, `running`, `paused`, `finished`, `aborted`; input commands `start`, `pause`, `resume`, `stop`, `finish`, `reset` (`msg.topic`); invalid transitions go to a status and are ignored,
- game timer (duration from the dialog or `msg.payload`), output on state change and every second while running; expiry → `finished` with reason `timeout`,
- publishes `gm/heartbeat` every second while `running` or `paused`,
- on start sends the implicit device command `game {active:true}` to every accepted, online device that has no `via` (the gateway forwards it to its CAN children); on stop, finish and abort sends `game {active:false}`; a device that does not confirm is listed in the node status and the game does not start,
- the whole state is one serialisable object,
- tests with fake timers: transitions, timer, heartbeat only in the two states, `game` sent to the gateway and to Wi-Fi nodes but not to children.

Definition of Done:
- nodered gate passes.

## [ ] TASK-661 — Reset fan-out, aborted detection, gating

Requirements:
- `reset`: sends the implicit device command `reset` to every accepted device without `via` and to every child (the gateway forwards child commands over SDO), which clears the fail-safe latch and turns outputs off; returns to `idle` when every device reports `failsafe: false`,
- on start-up, and whenever an accepted device reports `failsafe: true` during a game, the game state becomes `aborted`; it never leaves `aborted` without `reset`,
- `hq-event` and `hq-command` get the option "only while the game is running", bound to an `hq-game` node,
- tests for the three behaviours.

Definition of Done:
- nodered gate passes.

## [ ] TASK-662 — Reference flow and dashboard

Requirements:
- create `nodered/examples/reference-room.json`: tag on `altar_reader.rfid` → check against a list in a function node → `door_1.unlock` → `lamp_1.on`; start/stop/reset buttons, timer, device status (online, fail-safe latch) and last events on Dashboard 2.0 (`@flowfuse/node-red-dashboard` as an optional peer dependency),
- test: the flow file loads in the test helper with the package nodes.

Definition of Done:
- nodered gate passes.

---

# ER-10 — Simulator and end-to-end test

## [ ] TASK-663 — Simulator environment

Requirements:
- create `docker/escape_room/docker-compose.yml`: Mosquitto (no anonymous access, users and ACL files per `docs/ESCAPE_ROOM_POC.md` §5.5: each device its own prefix, the gateway its prefix and the prefixes of its children, Node-RED as in TASK-652) and Node-RED with `nodered/` installed and the reference flow,
- create `scripts/escape_room_sim.sh`: creates `vcan0` when permitted, starts the POSIX gateway (default controller timeout, TASK-700) and two POSIX nodes with distinct node ids and serials, each with its own storage directory so parameters persist across restarts,
- document in `examples/escape_room/README.md`.

Definition of Done:
- files exist; `docker compose config` validates; the script exits non-zero with a clear message when `vcan` cannot be created.

## [ ] TASK-664 — End-to-end test

Requirements:
- create `scripts/escape_room_e2e_test.sh`:
  - starts the simulator; accepts the three devices and assigns roles, profiles and `failsafe` values through the admin endpoints,
  - starts the game; injects a 4-byte tag on the fake reader of a CAN node and of the gateway; asserts the lock output of the multi I/O node changed and the events were logged with the hex uid,
  - stops the Node-RED container; asserts every output reaches its configured fail-safe value and `failsafe: true` is published by all three devices,
  - starts Node-RED again; asserts the game shows `aborted`, the latch stays set, and a `reset` from the admin endpoint clears it,
  - restarts the gateway process while the nodes run; asserts both children reappear,
  - restarts one node process; asserts its stored parameters were kept (no write-back logged),
- reports NOT RUN when Docker or `vcan` is unavailable; add it to `scripts/validate_broker_integration_tests.sh`.

Definition of Done:
- script exists; run locally with the result (PASS or NOT RUN) stated in the task report.

---

# ER-11 — Product template

## [ ] TASK-665 — Product template built by the test suite

Requirements:
- create `examples/product_template/` with the layout of `docs/ESCAPE_ROOM_POC.md` §9.2: `Kconfig`, `CMakeLists.txt`, `layers.yml`, `contracts/devices/template_node.yaml` (with its `canopen` section including any extra TPDO COB-IDs), one component with an RFID driver stub (host mock implementing `hq_rfid_driver_t`, returning raw uid bytes), `firmware/node/` (host main and ESP-IDF project through `cmake/hq_product_esp.cmake`, per-target `sdkconfig.defaults.<target>`, node id from stored configuration), `nodered/`, `deploy/`,
- the template refers to the platform only through one variable (`HQ_PLATFORM_DIR`), so it works unchanged when the platform is a submodule,
- extend `tests/tools/test_product_extension.py`: copy the template to a temporary directory, build it for the host, run `check_deps.py` with its `layers.yml`; with `IDF_PATH` also build its ESP project from a clean directory.

Definition of Done:
- build passes, tools gate passes.

## [ ] TASK-666 — Product documentation

Requirements:
- rewrite `docs/PRODUCT_EXTENSION.md`: creating a product repository from the template, adding `hq_platform` as a submodule pinned to a tag (`git submodule update --init --recursive`), where contracts, drivers, boards, firmware variants, flows and deployment go, what a product must never do,
- note that the RC522 driver is product code until the HAL has an SPI interface, and that it delivers raw uid bytes,
- document the per-target pin defaults and the node-id configuration a product must provide.

Definition of Done:
- file updated; links resolve.

---

# ER-12 — Release

## [ ] TASK-667 — Compatibility statement and backlog clean-up

Requirements:
- create `docs/COMPATIBILITY.md`: table platform tag ↔ MQTT contract version ↔ device `schema_version` ↔ catalogue version ↔ Node-RED package version, the rule for bumping each, and what a gateway does with a node of a different revision (TASK-676),
- `.github/workflows/build.yml`: publish the generated catalogue JSON as a build artefact,
- `docs/ARCHITECTURE_BACKLOG.md`: update F-03 (Node-RED slot implemented, Ethernet open), F-13 (object dictionary generated, run-time node id, LSS still open), F-22; `docs/ESCAPE_ROOM_POC.md` status line.

Definition of Done:
- contracts and tools gates pass; files exist.

## [ ] TASK-668 — Move the Node-RED package to its own repository (owner)

Needs the owner: a new repository and a release tag cannot be created by an implementer.

Requirements:
- after the owner creates the repository: move `nodered/` with history, consume the catalogue artefact of TASK-667 instead of generating it in `prepare`, remove the `nodered` job from this repository's workflow, update `docs/COMPATIBILITY.md` and `examples/product_template/nodered/package.json`.

Definition of Done:
- `nodered/` no longer exists here; both repositories build.
