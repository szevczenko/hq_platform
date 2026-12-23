# hq_homeassistant — Home Assistant MQTT discovery (integrations layer)

Second implementation of the integration contract `hq_integration.h`
(`src/integrations/hq_integration/include/hq_integration.h`). The profile
selects it with `CONFIG_HQ_INTEGRATION_HOMEASSISTANT=y`; the component symbol
`HQ_HOMEASSISTANT` follows that choice, so the image contains either this
implementation or the ThingsBoard one — never both, and never neither by
accident.

| File | Purpose |
| --- | --- |
| `include/ha_discovery.h`, `ha_discovery.c` | pure-logic builder of the discovery topics and documents (cJSON only) |
| `ha_integration.c` | `hq_integration.h` implementation on top of the MQTT client (`hq_mqtt`) |

## What the integration does

`hq_integration_init()` starts the broker session (`mqtt://` or `mqtts://`; the
integration id is the MQTT client id and the user name, the credential is the
password), publishes one **discovery document per entity** of the platform
entity set and the `online` availability message. The documents are published
again on every reconnect, so a broker restart or a Home Assistant restart finds
the device.

### Verified TLS transport

An `mqtts://` endpoint is only accepted together with the TLS material of the
contract (`hq_integration.h`, "Verified TLS transport"):

| Configuration field | Meaning |
| --- | --- |
| `ca_path` | PEM CA bundle that verifies the broker; **required** for `mqtts://` |
| `client_cert_path` | PEM client certificate (mutual TLS); optional, together with `client_key_path` |
| `client_key_path` | PEM client key (mutual TLS); optional, together with `client_cert_path` |

The adapter configures that session with `mqtt_config_apply_verified()` (never
with the raw `mqtt_config_init()` + setter sequence), which

* turns TLS on and clears skip-verify, so the broker certificate is always
  verified against the caller's CA and its host name - the contract has no knob
  that could lower verification;
* resolves the CA/cert/key from their paths (the transport's `/cert/...` store
  form) and refuses an unreadable one;
* records the values as the *verified snapshot* and registers the
  configuration-owner validation callback, so every later reconnect is
  re-validated against that same snapshot.

Consequences enforced during init, all as `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`:

* `mqtts://` without `ca_path` (an encrypted but unverified session is not a
  supported mode);
* a half-specified client identity (a certificate without its key, or the
  reverse);
* any TLS material on an `mqtt://` endpoint, whose plaintext session cannot use
  it.

The adapter is the single owner of the snapshot: a second init re-applies the
values of its own configuration, and an external verified apply made *before*
init (the rejected "external transport owner" composition) is replaced by the
adapter's snapshot. A product therefore passes its certificate paths through
`hq_integration_config_t` instead of applying them itself. `deinit()` releases
the snapshot with the session.

`mqtt://` sessions are unchanged: they keep the plaintext setter sequence, apply
no TLS material and register no gate.

| Operation (`hq_integration.h`) | Home Assistant mapping |
| --- | --- |
| `hq_integration_init()` | broker session, discovery documents, `online` availability |
| `hq_integration_publish_state()` | the state document on `hq/v1/<site>/<id>/state` |
| `hq_integration_on_command()` | subscription of `hq/v1/<site>/<id>/cmd/+`, result on `hq/v1/<site>/<id>/cmd/<name>/res` |
| `hq_integration_status()` | `READY` once the session is up and the discovery documents are published |
| `hq_integration_deinit()` | `offline` availability, broker session stopped |

The topics are the platform MQTT contract (`contracts/mqtt.asyncapi.yaml`):
`device_state`, `device_availability`, `device_command` and
`device_command_result`. The site namespace defaults to `default` when the
configuration does not set `site_id`.

The availability topic is reported at both ends of a session. `online` is
published on every (re)connect; an *unclean* loss (power cut, panic, RF loss
without a FIN) is reported by the broker **last will** the integration registers
on the availability topic before every connect (`offline`, retained, QoS 1), so
Home Assistant sees the entity go unavailable immediately; and
`hq_integration_deinit()` publishes `offline` itself before stopping the
session, because the MQTT DISCONNECT of a clean shutdown suppresses the will.
The will is cleared on deinit, so a later session never inherits it.

## Discovery format

Home Assistant discovers an entity from one JSON document on

```text
homeassistant/<component>/<node_id>/<object_id>/config
```

For a `switch` description (node `lamp01`, site `default`) — this is the
generic builder example, *not* the example entity set, which describes the
dimmable `light` of "The entity set" below:

```json
{
  "name": "Light",
  "unique_id": "lamp01_light",
  "state_topic": "hq/v1/default/lamp01/state",
  "value_template": "{{ 'ON' if value_json.light.on else 'OFF' }}",
  "availability_topic": "hq/v1/default/lamp01/availability",
  "command_topic": "hq/v1/default/lamp01/cmd/set_light",
  "device": {
    "identifiers": ["lamp01"],
    "name": "Lamp",
    "manufacturer": "hq_platform",
    "model": "hq_homeassistant"
  }
}
```

Keys whose value is Home Assistant's own default are left out, so a document
stays inside one MQTT message of the platform client
(`HA_DISCOVERY_PAYLOAD_MAX_BYTES`, the same bound as `MQTT_APP_MESSAGE_MAX_LEN`):

* `payload_available` / `payload_not_available` default to `online` / `offline`,
  which is exactly what the availability topic carries;
* `payload_on` / `payload_off` (and the switch `state_on` / `state_off`) default
  to `ON` / `OFF`, which is what the value templates render;
* the light `on_command_type` defaults to `last` and its `brightness_scale` to
  `255`;
* `unit_of_measurement`, `device_class`, `state_class`, `command_template`,
  `brightness_command_template` and `sw_version` appear only when the entity
  description sets them.

`ha_discovery_payload()` therefore builds a document for any entity description,
not just the platform set; `tests/hq_homeassistant/ha_discovery_test.c` compares
the generated documents with the reference documents of the format.

### Dimmable light

`HA_DISCOVERY_COMPONENT_LIGHT` describes a dimmable light in Home Assistant's
*default* schema, which keeps the per-entity contract of the other components:
the state and the brightness are two templates over the **same** state
document, and both commands stay on `hq/v1/<site>/<id>/cmd/<name>`:

```json
{
  "name": "Light",
  "unique_id": "lamp01_light",
  "state_topic": "hq/v1/default/lamp01/state",
  "state_value_template": "{{ 'ON' if value_json.light.on else 'OFF' }}",
  "availability_topic": "hq/v1/default/lamp01/availability",
  "command_topic": "hq/v1/default/lamp01/cmd/set_light",
  "brightness_state_topic": "hq/v1/default/lamp01/state",
  "brightness_value_template": "{{ value_json.light.brightness }}",
  "brightness_command_topic": "hq/v1/default/lamp01/cmd/set_brightness",
  "brightness_command_template": "{\"brightness\": {{ value }}}",
  "brightness_scale": 100,
  "device": { "identifiers": ["lamp01"], "...": "..." }
}
```

(The document above is a description that overrides every optional key; the
example entity set itself leaves `on_command_type` at Home Assistant's default
`last`, so that key is omitted from the published document — see "The platform
entity set" below.)

* `state_value_template` is the key name Home Assistant documents for a light;
  the switch/sensor `value_template` stays as it is for those components.
* The brightness pair (`brightness_value_template` plus `brightness_command`) is
  all-or-nothing: a `brightness_command_topic` without a state topic would make
  Home Assistant optimistic and show a brightness the device never confirmed, so
  the builder rejects half a pair. A light without the pair is a valid on/off
  light.
* `brightness_scale` (`1..65535`, `0` = Home Assistant's default) bounds the
  device brightness range: `light.brightness` is a value in `0..brightness_scale`.
* `on_command_type` (`first` / `last` / `brightness`) decides when Home
  Assistant sends `payload_on` relative to the brightness command.
* The RGB pair (`rgb_value_template` plus `rgb_command`) adds Home Assistant's
  `rgb_*` keys (`rgb_state_topic`, `rgb_value_template`, `rgb_command_topic`,
  `rgb_command_template`). It is all-or-nothing for the same reason as the
  brightness pair and independent of it. See "RGB light" below.

### RGB light

A product with a colour output gives its light entity a `color_path` and `color_command` (see `smart_home_entities_rgb` in `examples/common/smart_home_entities.h`). The
light is still ONE Home Assistant entity (same discovery topic and unique id);
its document adds the colour, which Home Assistant shows as a colour picker:

```json
{
  "...": "...the dimmable light keys above...",
  "rgb_state_topic": "hq/v1/default/lamp01/state",
  "rgb_value_template": "{{ value_json.light.rgb | join(',') }}",
  "rgb_command_topic": "hq/v1/default/lamp01/cmd/set_color",
  "rgb_command_template": "{\"red\": {{ red }}, \"green\": {{ green }}, \"blue\": {{ blue }}}"
}
```

* The state document carries `light.rgb` as `[red, green, blue]`, each
  `0..255`; the template renders it as the
  `red,green,blue` string Home Assistant expects.
* `set_color` delivers `{"red":0..255,"green":0..255,"blue":0..255}` to the
  handler. Colour and brightness are two commands: when a light has both a
  brightness and an RGB topic, Home Assistant sends the colour at full
  brightness and the brightness on its own topic, so `set_color` changes the
  colour only and `set_brightness` the brightness only.
* The document is larger than the dimmable one (905 bytes for `lamp01`, 985 for
  `klc-kitchen-99`, with the default site). It fits `HA_DISCOVERY_PAYLOAD_MAX_BYTES`
  for every identity up to the contract maximum with the default site; a 64
  character site id on top of 64 character identities does not fit, and the
  adapter then publishes the dimmable light document instead and logs a warning
  (the colour command keeps working, only the colour picker is missing).

## The entity set

The adapter has no built-in entities. The product passes its own set in
`hq_integration_config_t::entities` / `entity_count` (up to
`HQ_INTEGRATION_ENTITIES_MAX`); each `hq_integration_entity_t` names a kind
(sensor, binary sensor, light), the paths it reads in the state document and
the commands it sends. Strings are not copied and must outlive the adapter. A
product with no entities publishes no discovery. The set used by the example,
and by the tests, is in `examples/common/smart_home_entities.h`:

**Migration:** `rgb_light` and `HQ_INTEGRATION_LIGHT_*` were removed; pass
`entities` instead (`smart_home_entities_rgb` for the colour light).


```json
{
  "light": { "on": true, "brightness": 42 },
  "uptime_ms": 1234,
  "state": "online"
}
```

| Entity | Home Assistant component | Value template | Command |
| --- | --- | --- | --- |
| `light` | `light` (dimmable, `light.on` / `light.brightness`; RGB with a colour path: `light.rgb`) | `value_json.light.on`, `value_json.light.brightness`, `value_json.light.rgb` | `set_light`, `set_brightness`, `set_color` (RGB only) |
| `uptime` | `sensor` (ms, `measurement`) | `value_json.uptime_ms` | — |
| `online` | `binary_sensor` (`connectivity`) | `value_json.state == 'online'` | — |

The dimmable light is one Home Assistant `light` entity, not a `switch` plus a
separate brightness widget: Home Assistant shows a single control whose
brightness range is `brightness_scale` = the entity's `level_max`
(100), so its own 0..255 brightness is converted to and from the device range in
both directions. `on_command_type` stays at Home Assistant's default `last`, so
switching the light on sends `set_brightness` before `set_light`.

Home Assistant sends its own `ON` / `OFF` payload on the `set_light` command
topic. `hq_integration_command_t::payload_json` is always a JSON object, so a
payload that is not one is delivered wrapped: `ON` arrives as
`{"payload":"ON"}`. An empty payload arrives as `{}`. The brightness command
carries the object of `brightness_command_template`: `{"brightness": 42}`.

The adapter is thin by design: it forwards both payloads to the single
registered handler and relays its answer on `.../cmd/<name>/res`, so the lamp and
its range belong to the application. A product with a narrower range (the
`hq_led_lamp` set of the product plan, for example) answers
`HQ_INTEGRATION_COMMAND_REJECTED` with the reason in the response instead of
clamping, and publishes the state it actually applied.

## Tests

* `tests/hq_homeassistant/ha_discovery_test.c` — topics, escaping, bounds and
  the discovery documents against the reference documents (runs in every
  profile, the builder is pure logic);
* `tests/hq_homeassistant/ha_integration_test.c` — the contract implementation
  against the `mqtt_app.h` double (discovery of the whole entity set on init and
  reconnect, the light document with both value templates and commands, the
  state topic, the command subscription and result for `set_light` and
  `set_brightness`, the out-of-bounds brightness rejection, availability,
  deinit); built only when `CONFIG_HQ_HOMEASSISTANT` is enabled;
* `tests/hq_homeassistant/ha_will_broker_test.c` — the availability will against
  a real broker;
* `tests/hq_homeassistant/ha_broker_test.c` — the light entity end to end
  against a real broker (discovery documents, on/off and brightness command
  flow with the answers on `.../cmd/<name>/res`, rejection of an out-of-bounds
  brightness); all three broker suites are driven by
  `scripts/validate_broker_integration_tests.sh` and exit `77` when no broker is
  available;
* `tests/hq_homeassistant/ha_mtls_broker_test.c` — the adapter over **mutual
  TLS** against a broker whose listener demands a client certificate: the
  verified-transport composition (discovery/state/availability on the wire), the
  availability will on an unclean kill, and the negative cases (a client signed
  by an unknown CA, a hostname-mismatch endpoint, a plaintext CONNECT against
  the TLS port) with verification never bypassed;
* `tests/hq_homeassistant/ha_verified_transport_test.c` — the verified-TLS
  contract against the **real** `mqtt_config` codec with the `mqtt_app.h`
  double (`MQTT_APP_MOCK_REAL_CONFIG`): an `mqtts://` init with CA and client
  certificate/key produces SSL on, skip-verify off and the CA/cert/key installed
  with their resolved PEM, a missing CA / unreadable certificate / TLS material
  on `mqtt://` is rejected, a second init after an external verified apply keeps
  the material, and `deinit()` leaves no snapshot behind.
