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

For the light switch of the platform entity set (node `lamp01`, site `default`):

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
  "on_command_type": "brightness",
  "brightness_scale": 100,
  "device": { "identifiers": ["lamp01"], "...": "..." }
}
```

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

## The platform entity set

The state document the platform publishes is described once, in
`ha_integration.c`:

```json
{
  "light": { "on": true },
  "uptime_ms": 1234,
  "state": "online"
}
```

| Entity | Home Assistant component | Value template | Command |
| --- | --- | --- | --- |
| `light` | `switch` | `value_json.light.on` | `set_light` |
| `uptime` | `sensor` (ms, `measurement`) | `value_json.uptime_ms` | — |
| `online` | `binary_sensor` (`connectivity`) | `value_json.state == 'online'` | — |

Home Assistant sends the canonical `ON` / `OFF` payload of the switch on the
command topic. `hq_integration_command_t::payload_json` is always a JSON object,
so a payload that is not one is delivered wrapped: `ON` arrives as
`{"payload":"ON"}`. An empty payload arrives as `{}`.

## Tests

* `tests/hq_homeassistant/ha_discovery_test.c` — topics, escaping, bounds and
  the discovery documents against the reference documents (runs in every
  profile, the builder is pure logic);
* `tests/hq_homeassistant/ha_integration_test.c` — the contract implementation
  against the `mqtt_app.h` double (discovery on init and reconnect, state topic,
  command subscription and result, availability, deinit); built only when
  `CONFIG_HQ_HOMEASSISTANT` is enabled.
