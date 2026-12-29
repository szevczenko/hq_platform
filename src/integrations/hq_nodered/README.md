# hq_nodered — Node-RED bridge (integrations layer)

Third implementation of the integration contract `hq_integration.h`
(`src/integrations/hq_integration/include/hq_integration.h`). The profile
selects it with `CONFIG_HQ_INTEGRATION_NODERED=y`; the component symbol
`HQ_NODERED` follows that choice, so the image contains exactly one
implementation of the contract — the ThingsBoard one, the Home Assistant one or
this one — never two and never none by accident.

| File | Purpose |
| --- | --- |
| `nodered_integration.c` | `hq_integration.h` implementation |
| `Kconfig` | component symbol `HQ_NODERED` (derived from the integration choice), `HQ_NODERED_COMMAND_WINDOW`, `HQ_NODERED_WORKER_STACK_SIZE` and `HQ_NODERED_HEALTH_PERIOD_S` |

The component exports no header of its own: the contract is `hq_integration.h`,
the topic layout is the platform MQTT contract
(`contracts/mqtt.asyncapi.yaml`) and the consumer is the Node-RED package
(`nodered/`).

## State of the component

The component implements the whole contract — the broker session, the
availability last will, the retained `meta`, `availability` and `state`
documents, commands and their results, the controller heartbeat, events, the
periodic health document, child devices, and the readiness reported by
`hq_integration_status()`:

| Operation (`hq_integration.h`) | Result |
| --- | --- |
| `hq_integration_init()` | validates the configuration, registers the availability will, connects, arms the health timer |
| `hq_integration_publish_state()` | `state_payload` envelope on the state topic, retained |
| `hq_integration_deinit()` | stops and deletes the health timer, publishes `offline` (retained), drops the command subscriptions and sends the MQTT DISCONNECT |
| `hq_integration_status()` | `OFFLINE` before init and after deinit, `CONNECTING` while the session is down, `READY` once `meta` of the session is published |
| `hq_integration_on_command()` | persistent subscription of `hq/v1/<site>/<id>/cmd/+`; validates the `command_payload` envelope, rejects an expired command, answers a duplicate from the idempotency window and otherwise publishes the result on `.../cmd/<name>/res` |
| `hq_integration_publish_event()` | `event_payload` on the event topic (QoS 1, not retained) with a monotonic `seq` and `event_id` = `<boot id>-<seq>` |
| `hq_integration_on_controller_heartbeat()` | registers the handler of the room heartbeat; subscribes to `hq/v1/<site>/<room>/gm/heartbeat` when `room_id` is configured, validates every payload and takes its `ts` as the wall clock |
| `hq_integration_add_child()` / `remove_child()` | announces a child under `hq/v1/<site>/<child id>/...` and, when removed, publishes `offline` and clears its retained topics with empty retained payloads |
| `hq_integration_set_child_online()` | retained `online` / `offline` on the availability topic of the child |
| `hq_integration_publish_child_state()` / `publish_child_event()` | retained `state_payload` envelope and event document of the child |
| `hq_integration_on_child_command()` | one persistent subscription `hq/v1/<site>/<child>/cmd/+` per child; validates and answers the command on the result topic of the addressed child |

### The session

`hq_integration_init()` accepts a plaintext `mqtt://` endpoint only: TLS and
per-device certificates are outside the POC (`docs/ESCAPE_ROOM_POC.md` §1.3), so
an `mqtts://` endpoint and any TLS material on a plaintext endpoint are refused
with `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`. `integration_id` is the device id of
the topic namespace and the MQTT client id and user name; `site_id` defaults to
`default`. Both are validated against the topic alphabet (`a-z`, `0-9`, `_`,
`-`).

On **every** connect the bridge first finishes pending child removals (`offline`
and the empty retained clears of each tombstone). Then the device publishes, in
this order and retained:

1. `meta` — `{v, device_type, contract_rev, fw_version, name, entities}` from
   the contract identity of the configuration (`meta_entities_json` is the
   `entities` array, `[]` when absent);
2. `availability` = `online`;
3. the last state document of the device, when there is one.

The announcements of the children follow, and then the child events that were
refused earlier. What the transport did not take stays pending and is retried
by the worker task in the same order.

The state is retained by the broker, so a consumer that starts later rebuilds
the same view from the three documents. The availability topic has the broker
last will registered before the session starts (`mqtt_app_set_will()`:
`offline`, retained, QoS 1), which reports a session that ends without an MQTT
DISCONNECT; `hq_integration_deinit()` publishes `offline` itself, because its
DISCONNECT suppresses the will.

### The state document

`hq_integration_publish_state()` takes the state of the entity instances, keyed
by entity instance identifier, and publishes the `state_payload` envelope of the
contract around it:

```json
{ "out1": { "on": true }, "in1": { "active": false } }
```

```json
{ "v": 1, "ts": 1234, "failsafe": false,
  "entities": { "out1": { "on": true }, "in1": { "active": false } } }
```

The device-wide members of the envelope that the adapter cannot know are lifted
out of the caller's document when it carries them: a boolean `failsafe`, an
object `params`, and from a gateway an array `rejected_nodes` and a number
`oversize_state_nodes` (all reserved names). Every other member of the document
becomes the `entities` object of the envelope. A document that is not a JSON
object, that carries a reserved member of the wrong type, or that does not fit
the `state_payload` bound is rejected with `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`;
the last published document is kept and republished on the next connect, so a
publication that failed on the wire is not lost on a reconnect.

The bound of the complete `state_payload` envelope is the smaller of
`HQ_INTEGRATION_STATE_MAX_BYTES` (4096 bytes) plus 128 bytes of envelope and
one MQTT message: `CONFIG_MQTT_APP_MESSAGE_MAX_LEN` including the NUL (1536 by
default). The adapter never caches a document the transport would always reject;
`defconfig/posix_nodered.defconfig` raises the message bound to 4224 so the full
contract state document fits one publication.

`ts` is the millisecond clock of the device: the uptime of the device until the
first game-controller heartbeat, the wall clock of the contract (milliseconds
since the Unix epoch) from then on.

### The wall clock and the controller heartbeat

The device has no RTC and the local network has no NTP server, so the wall
clock is taken from the game controller: the `ts` of the last
`hq/v1/<site_id>/<room_id>/gm/heartbeat` plus the uptime elapsed since it
arrived. Before the first heartbeat the clock is unknown — the documents of the
device carry its uptime and `expires_at` of a command is not checked.

The heartbeat subscription belongs to the room: when `room_id` is configured,
`hq_integration_init()` registers one persistent subscription on
`hq/v1/<site_id>/<room_id>/gm/heartbeat` (QoS 0); without a `room_id` no
heartbeat subscription is made. Every message is validated as a
`heartbeat_payload` of `contracts/mqtt.asyncapi.yaml` (`v` = 1, integer `ts` and
`seq`, optional string `gm_id`, no unknown members).
`hq_integration_off_controller_heartbeat()` returns only when no call of the
removed handler is running (except when a handler removes a listener itself). A valid heartbeat moves the
wall clock and is delivered to the handler registered with
`hq_integration_on_controller_heartbeat()`; a malformed message is ignored and
neither moves the clock nor reaches the handler.

### Commands

`hq_integration_on_command()` registers one persistent subscription on
`hq/v1/<site_id>/<device_id>/cmd/+` (removed again by a `NULL` handler or by
`hq_integration_deinit()`). Every command is a `command_payload` document of
the contract:

```json
{ "v": 1, "ts": 1766000000000, "command_id": "c-1", "corr_id": "r-1",
  "expires_at": 1766000060000, "params": { "on": true } }
```

The envelope is validated before it reaches the handler: an unknown or
non-integer `v`, a missing `command_id`, `corr_id`, `ts` or `expires_at`, a
malformed member or an unknown member is answered on `.../cmd/<name>/res` with
`ok: false` and `code: "malformed"`, and the handler is not called. A valid
command delivers its wire name and its `params` object (an empty object when
absent) to the handler of `hq_integration_on_command()`; reception is bounded by
one MQTT message (`CONFIG_MQTT_APP_MESSAGE_MAX_LEN`), the same bound the
transport enforces. An `ACCEPTED` or `REJECTED` answer is published on
`.../cmd/<name>/res` (QoS 1, not retained) as a `command_result_payload` with
`v`, `ts`, `corr_id` (the complete identifier of the request, bounded so the
result still fits one MQTT message), `ok`, `code`, optional `error` and the
handler's response as the nested `response` member - any JSON value it
returned, not only an object. A command whose handler answers `UNHANDLED`, a
command that reaches the bridge with no handler registered for it and a command
name longer than the handler can be given are answered with `ok: false` and
`code: "unknown_command"`. Without any command subscription (neither handler
registered) the bridge receives nothing and so answers nothing; the child
handler alone also keeps the gateway's own command subscription. The default
codes are `ok` for an accepted command, `rejected` for a rejected one and
`malformed` for an invalid envelope; a string `code` in the handler's response
takes precedence, as does a string `error`. A non-empty handler response that
is not valid JSON is never silently dropped: it is answered with `ok: false`,
`code: "error"` and `error: "invalid handler response"`.

A handler that cannot finish in its transport callback returns `DEFERRED`.
That answer publishes nothing and ignores the synchronous response buffer. The
handler copies `hq_integration_command_t::defer_token` and later calls
`hq_integration_publish_deferred_result()` from its stepping context with an
`ACCEPTED` or `REJECTED` outcome and the same bounded JSON response. The bridge
keeps the device id, command name, `command_id` and complete `corr_id` until
then. A redelivery of a pending `command_id` is not delivered again; once the
deferred result is published it enters the idempotency window like a
synchronous result. Deinitialization discards pending tokens.

While the session is down, or when the publish cannot be queued, the call
returns an error and keeps the token: the caller repeats it. Each refused call
restarts the deadline below; a completion that is not repeated is published
when the deadline expires.

No deferred command expires while the session is down, so an outage neither
drops a held completion nor answers `timeout` for a command whose completion the
caller has not offered yet (a caller may stop at the first refusal and keep the
rest queued). On reconnect:

* a held completion whose deadline passed during the outage is published at
  once; repeating it afterwards returns `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`,
* a command without a completion, whether it ran or was never carried out,
  gets a full deadline again and is answered `timeout` only when that passes too.

A result the transport queue refuses at its deadline stays pending and is tried
again.

A deferred command that is not completed within
`CONFIG_HQ_NODERED_DEFERRED_TIMEOUT_MS` (default 10000) is answered with
`ok: false` and `code: "timeout"` and released. The answer enters the
idempotency window. A later completion publishes nothing and returns
`HQ_INTEGRATION_ERR_INVALID_ARGUMENT`.

### Idempotency window and expiry

QoS 1 delivers a command twice, so the bridge keeps the last
`CONFIG_HQ_NODERED_COMMAND_WINDOW` (`HQ_NODERED_COMMAND_WINDOW`, default 16,
range 1..64) `command_id` values with the result it answered. A command whose
`command_id` is still in the window is answered from that result — the
`corr_id` of the delivery being answered, the `ok`, `code`, `error` and
`response` of the outcome the device gave — and never reaches the handler
again; the oldest command leaves the window when it is full. The window belongs
to the session: `hq_integration_deinit()` clears it, a reconnect keeps it.
Every `command_id` a valid envelope can carry is kept, whatever its length: an
id longer than 64 characters (the inline field of a window record) is held on
the heap, because the contract bounds a `command_id` only by the size of the
message it arrives in. A command whose id cannot be stored at all — the heap is
exhausted — is still delivered and answered, and the omission is logged.

Once a controller heartbeat has given the device a wall clock, a command whose
`expires_at` lies in the past is answered with `ok: false` and
`code: "expired"` and is not delivered to the handler. The duplicate check runs
first, so a redelivery of a command that has already been answered — including
one that arrived after its expiry — repeats that answer. Before the first
heartbeat `expires_at` is not checked at all.

### Events

`hq_integration_publish_event()` publishes one `event_payload` of the contract
on `hq/v1/<site_id>/<device_id>/event`, QoS 1 and never retained:

```json
{ "v": 1, "ts": 1766000000000, "seq": 7, "event_id": "000004d2-7",
  "entity": "reader", "name": "tag_detected", "data": {"uid": "04a1b2c3"} }
```

* `entity` and `name` are identifiers of the contract alphabet
  (`[a-z][a-z0-9_]*`, at most 32 and 48 characters), the alphabet the Node-RED
  catalogue keys the entity types and their events by;
* `data` is the optional JSON object of the event data and is left out when the
  caller passes NULL or an empty string;
* `seq` only ever moves forward, and it advances only once the event is on the
  wire, so a publication that failed is retried with the same `seq` and
  `event_id` instead of a gap;
* the counter stops at its last value instead of wrapping: the event numbered
  `4294967295` is the last one of a boot and the next publication is refused
  with `HQ_INTEGRATION_ERR_NO_RESOURCE`, because an `event_id` numbered 1 again
  would be taken for the first event of this boot and dropped as a duplicate;
* `event_id` is `<boot id>-<seq>`. The boot id is a random 32-bit number drawn
  at `hq_integration_init()` (`esp_random()` on ESP, `getrandom()` on POSIX) in
  eight hex digits: it is the half that keeps the first event of a restart from
  being de-duplicated as an event of the previous boot;
* events may be published from several threads: each gets its own `seq`.

A missing or unusable `entity` or `name`, a `data` document that is not a JSON
object and a document larger than one MQTT message are rejected with
`HQ_INTEGRATION_ERR_INVALID_ARGUMENT`; a session that is down answers
`HQ_INTEGRATION_ERR_NOT_CONNECTED`.

The `event_payload` is built whole or not at all: a member that could not be
allocated fails the publication with `HQ_INTEGRATION_ERR_NO_RESOURCE` instead
of putting a document the schema refuses on the wire, and a refused event does
not spend its sequence number.

### Child devices

A child behind the gateway (`hq_integration_add_child()`) is its own device in
the `hq/v1` namespace: `hq/v1/<site_id>/<child id>/{meta,availability,state,event}`
and `hq/v1/<site_id>/<child id>/cmd/<name>`. Its retained `meta` carries the
contract identity of the child and `via` = the gateway id; its `availability`,
`state` and `event` documents use the same envelopes as the gateway, with the
child's own event sequence. A child is announced as soon as it is added (when
the session is up) and again on every reconnect, starting offline until
`hq_integration_set_child_online()` says otherwise. The broker last will covers
the gateway only, so the reconnect republishes each child's availability itself.
The transport command queue is bounded and cannot drain while the connect
callback runs on its poll thread: announcements that did not fit stay pending
and a periodic OSAL timer of the integration retries them (as does the next
API call), so no child document waits for another reconnect to arrive.

The timer only wakes a task of the integration (stack
`CONFIG_HQ_NODERED_WORKER_STACK_SIZE`, default 4096), which does the retries and
times deferred commands out. That work waits for the lock a command handler
runs under on the MQTT task, and a timer callback that waited there would stall
every software timer of the target. The health timer never takes that lock.

Every child has one persistent subscription
(`hq/v1/<site_id>/<child id>/cmd/+`), registered with the child (while the
child command handler is set) and dropped with it, so a broker ACL limited to
the prefixes of the gateway and its children (`docs/ESCAPE_ROOM_POC.md` §5.5)
grants them all. A subscription the broker refuses is logged, retried on every
reconnect and counted in `refused_subscriptions` of `hq_integration_status()`.
The client therefore needs `CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS` of at least
`HQ_INTEGRATION_CHILDREN_MAX` + 2 (the gateway's commands and the heartbeat).
The device id of the topic selects the child, the
`command_payload` envelope is validated exactly like a gateway command, and the
result is published on `hq/v1/<site_id>/<child id>/cmd/<name>/res`. The
idempotency window is keyed by device and `command_id`, so a child is its own
device for duplicates too. `hq_integration_remove_child()` publishes `offline`
on the child availability topic and clears the retained `meta`, `availability`
and `state` topics with empty retained payloads; the clean
`hq_integration_deinit()` marks every child offline, because the gateway's
DISCONNECT suppresses its will and the children have none.

`mqtt_app_publish()` only queues: the transport discards a publication when the
session drops before it was sent. The clears are therefore tracked
(`mqtt_app_publish_tracked()`), and the removed child keeps its slot as a
tombstone until the broker acknowledged all three. A clear that is lost starts
the cleanup over, `offline` included, on the next connect. A restart and a
revived child release the tickets they no longer read
(`mqtt_app_publish_release()`), so the clears never hold more than three of the
transport's entries per child.
`hq_integration_remove_child()` returns `HQ_INTEGRATION_OK` once the whole
cleanup is queued, and `NOT_CONNECTED` / `TRANSPORT` while part of it could not
be (a disconnect, or a full transport command queue); the retry finishes it.
While the tombstone only awaits acknowledgements, adding the same child again
takes its slot back. Adding a *different* child can answer `NO_RESOURCE` until
then when every other slot is in use. A removal that is still unacknowledged at
`hq_integration_deinit()` is forgotten.

### Health

`hq_integration_init()` arms an OSAL timer that publishes the `health` document
of the device on `hq/v1/<site_id>/<device_id>/health`, QoS 0 and not retained,
every `CONFIG_HQ_NODERED_HEALTH_PERIOD_S` seconds (`HQ_NODERED_HEALTH_PERIOD_S`,
default 30, range 0..3600; 0 switches the publication off and a profile that
keeps the air time of a device for its functions leaves it at 0):

```json
{ "v": 1, "ts": 1766000000000, "uptime_ms": 95000, "reconnects": 2,
  "free_heap_bytes": 184320 }
```

* `ts` is the clock of the documents of the device (see the wall clock above),
  `uptime_ms` the monotonic uptime; both come from one snapshot taken under the
  state lock, so a heartbeat recorded beside it is either entirely present or
  entirely absent;
* `reconnects` counts the times the broker session was re-established since
  `hq_integration_init()`: 0 for a session that never dropped, 1 after the first
  reconnect;
* `free_heap_bytes` comes from `osal_task_get_free_heap_bytes()` and is left
  out when the platform reports no heap statistic (the host build has none, so
  the member is absent there and present on ESP-IDF).

The timer belongs to the session: `hq_integration_deinit()` stops and deletes
it before the session ends, and returns only once no health publication is
still running (the `osal_timer_delete()` guarantee of the OSAL). Only a delete
that returns `OSAL_SUCCESS` forgets the timer; while a delete keeps failing
(for example a full timer command queue), deinit retries it with the
`OSAL_MAX_DELAY` queue wait and reaches the `offline` publication, the
transport teardown and the session reset only after the timer is gone. A
context `osal_timer_delete()` refuses (the health timer callback itself, or a
platform without a completion wait) is logged; deinit keeps the timer and the
session and returns without tearing anything down. The same allocation record
covers a timer whose start failed: its cleanup delete follows the same rule,
so a failed delete leaves the handle for the next deinit instead of leaking
one of the bounded timer slots. A platform that cannot give the bridge a timer
logs it and keeps the session running: the health document is diagnostics, not
part of the availability contract.

The unit suite (`tests/hq_nodered`) compares the event and health documents
with the member sets of the schemas; run as `hq_nodered_tests --dump-payloads
<dir>` it also writes the documents it published, exactly as the transport
received them, and `tests/tools/test_codegen.py` validates those files against
`contracts/mqtt.asyncapi.yaml` with jsonschema.

## Target mapping

The behaviour the component implements is the `hq/v1` contract of
`hq_integration.h` and `docs/ESCAPE_ROOM_POC.md` §5:

| Topic | Purpose |
| --- | --- |
| `hq/v1/<site_id>/<device_id>/meta` | device contract identity and entity instances (retained) |
| `hq/v1/<site_id>/<device_id>/availability` | `online` / `offline`, with the MQTT last will (retained) |
| `hq/v1/<site_id>/<device_id>/state` | the state document (retained) |
| `hq/v1/<site_id>/<device_id>/event` | discrete entity events (QoS 1, not retained) |
| `hq/v1/<site_id>/<device_id>/health` | periodic liveness and diagnostics (QoS 0, not retained) |
| `hq/v1/<site_id>/<device_id>/cmd/+` and `.../cmd/<name>/res` | commands and their results |
| `hq/v1/<site_id>/<room_id>/gm/heartbeat` | game-controller heartbeat (`hq_integration_on_controller_heartbeat()`) |

## Profile

`defconfig/posix_nodered.defconfig` is the host profile that selects this
integration: POSIX, the MQTT stack and `CONFIG_HQ_INTEGRATION_NODERED=y`. It
builds nothing but the platform stack and this component, and a configuration
that selects the integration without `HQ_MQTT` is rejected
(`tests/config_negative/nodered_without_mqtt.defconfig`).
