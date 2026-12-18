# smart_home_ha — Home Assistant (MQTT discovery) example

Minimal smart-home device that reports to **Home Assistant** through MQTT
discovery instead of ThingsBoard. The application talks to the integration
through the integration-neutral contract `hq_integration.h`; the Home Assistant
protocol (discovery documents, state/availability topics, command
subscription) belongs to the `hq_homeassistant` component and never reaches the
application.

The example is the reference image of the `smart_home_ha` profile
(`defconfig/smart_home_ha.defconfig`). It builds on POSIX and on ESP-IDF; on
POSIX the Wi-Fi link is simulated and the example is started by a broker-less
smoke test (see [Test](#test)).

## What the example demonstrates

| Layer | Component | Use in the example |
| --- | --- | --- |
| core | `hq_osal` | time base, OTA slot and boot confirmation |
| core | `hq_storage` | littlefs storage partition (saved Wi-Fi credentials, ESP) |
| core | `hq_app_services` | `hq_app_state` lifecycle state machine and gates |
| connectivity | `hq_wifi`, `hq_net` | Wi-Fi management behind the network service |
| connectivity | `hq_wifi_provisioning` | captive portal + automatic fallback controller |
| connectivity | `hq_mongoose`, `hq_mqtt` | HTTP/DNS engine and the MQTT client |
| integrations | `hq_homeassistant` | MQTT discovery, state, availability and commands through `hq_integration.h` |

The boot sequence is the documented one:

```
BOOT -> FILESYSTEM -> CONFIGURATION -> NETWORK -> (PROVISIONING) -> TLS -> ONLINE
```

* **FILESYSTEM** — the ESP image mounts the littlefs `storage` partition;
* **CONFIGURATION** — the product configuration is validated;
* **NETWORK** — waits for the Wi-Fi link (`hq_net`);
* **PROVISIONING** — entered while the portal is open (no usable saved
  credential);
* **TLS** — waits for a ready broker session; the integration reports READY
  once its discovery documents are published;
* **ONLINE** — the state document is published and refreshed periodically.

There is no **SYNC** stage: `HQ_APP_GATE_SYNC` waits for the ThingsBoard
desired-state synchronization and depends on `HQ_THINGSBOARD`, so it disappears
with the integration choice. A gate the profile disables is not part of the
sequence at all.

## Required configuration

The example is built only when its complete stack is enabled. The reference
configuration is `defconfig/smart_home_ha.defconfig`.

### Profile symbols (`Kconfig` / defconfig)

| Symbol | Value | Why |
| --- | --- | --- |
| `CONFIG_HQ_PLATFORM_POSIX` | `y` | host profile (`CONFIG_HQ_PLATFORM_ESP=y` in the ESP profile) |
| `CONFIG_HQ_OSAL` | `y` | base of every component |
| `CONFIG_HQ_STORAGE`, `CONFIG_HQ_APP_SERVICES` | `y` | littlefs storage and `hq_app_state` |
| `CONFIG_HQ_WIFI`, `CONFIG_HQ_NET`, `CONFIG_HQ_NET_WIFI` | `y` | Wi-Fi link behind the network service |
| `CONFIG_HQ_MONGOOSE` | `y` | MQTT transport backend (and the portal engine) |
| `CONFIG_HQ_WIFI_PROVISIONING` (+`_AUTO_FALLBACK`) | `y` | captive portal |
| `CONFIG_HQ_MQTT`, `CONFIG_HQ_MQTT_BACKEND_MONGOOSE` | `y` | MQTT client |
| `CONFIG_HQ_INTEGRATION_HOMEASSISTANT` | `y` | exactly one integration (Home Assistant) |
| `CONFIG_HQ_APP_GATE_NETWORK`, `_PROVISIONING`, `_TLS` | `y` | wait for the link, the portal and the broker session |
| `CONFIG_HQ_APP_GATE_SYNC` | `n` | no ThingsBoard synchronization in this image |

`CONFIG_HQ_HOMEASSISTANT` follows the integration choice; it does not have to be
set by hand. `HQ_INTEGRATION` is a Kconfig **choice**, so a defconfig that
requests both ThingsBoard and Home Assistant fails at configuration time
(`scripts/validate_config.py`, negative test
`tests/config_negative/two_integrations.defconfig`) instead of producing an
image with two integrations or with the wrong one.

### ESP-IDF settings (sdkconfig)

`examples/smart_home_ha/esp/sdkconfig.defaults` carries the ESP-IDF settings of
the ESP profile: the OTA partition table and
`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`. The example calls `osal_ota_init()`
during boot and confirms the running image only after `hq_app_state` reached
`ONLINE` (all gates passed).

## Build

### POSIX (host)

```bash
cmake -B build_ha \
  -DHQ_DEFCONFIG=defconfig/smart_home_ha.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_ha
HQ_SMART_HOME_HA_BROKER_URL=mqtt://127.0.0.1:1883 \
  ./build_ha/examples/bin/smart_home_ha
```

### ESP-IDF

```bash
. $IDF_PATH/export.sh
idf.py -C examples/smart_home_ha/esp build
idf.py -C examples/smart_home_ha/esp -p /dev/ttyUSB0 flash monitor
```

The ESP project pins `defconfig/smart_home_ha_esp.defconfig` (the profile above
with the ESP platform and the OTA rollback requirement).

## Runtime knobs (host build)

| Variable | Default | Meaning |
| --- | --- | --- |
| `HQ_SMART_HOME_HA_BROKER_URL` | `mqtt://127.0.0.1:1883` | broker endpoint |
| `HQ_SMART_HOME_HA_NODE_ID` | `smart_home_ha` | integration id, discovery node id and `<device_id>` topic part |
| `HQ_SMART_HOME_HA_SITE_ID` | `default` | site namespace of the `hq/v1/<site>/<id>/...` topics |
| `HQ_SMART_HOME_HA_CA_PATH` | empty | PEM CA bundle of a verified `mqtts://` session (required for an `mqtts://` broker URL) |
| `HQ_SMART_HOME_HA_CLIENT_CERT` | empty | PEM client certificate for mutual TLS (optional, needs the key) |
| `HQ_SMART_HOME_HA_CLIENT_KEY` | empty | PEM client key for mutual TLS (optional, needs the certificate) |
| `HQ_SMART_HOME_HA_RUN_MS` | `0` (forever) | exit after N ms (test harness) |
| `HQ_SMART_HOME_HA_NETWORK_UP_MS` | `250` | simulated Wi-Fi link-up delay |
| `HQ_SMART_HOME_HA_PUBLISH_MS` | `5000` | state publication period |

The three TLS knobs are empty by default, so the example keeps a plaintext
session and needs no certificate. Pointing `HQ_SMART_HOME_HA_BROKER_URL` at an
`mqtts://` broker requires `HQ_SMART_HOME_HA_CA_PATH`; the integration refuses
an `mqtts://` endpoint without a trust anchor (`HQ_INTEGRATION_ERR_INVALID_ARGUMENT`,
an encrypted but unverified session is not a supported mode) and never lowers
hostname/CA verification. The paths have the transport's `/cert/...` store form.

The example passes those three values straight into
`hq_integration_config_t` (`ca_path`, `client_cert_path`, `client_key_path`) and
does nothing else about TLS: the adapter composes the verified session with
`mqtt_config_apply_verified()`, keeps the configuration-owner gate for every
reconnect and releases the snapshot on `hq_integration_deinit()`. The example
never calls `mqtt_config_apply_verified()`, `mqtt_config_set_*()` or
`mqtt_app_set_will()` itself — a second transport owner is a documented reject
(see [docs/archive/0002-ha-product-enablement.md](../../docs/archive/0002-ha-product-enablement.md)
and the platform README, "Home Assistant integration contract"). This is the
same composition `hq_led_lamp` uses in its product build.

## Published topics and payloads

State document (retained state topic, contract `device_state`):

```json
{
  "light": { "on": true, "brightness": 42 },
  "uptime_ms": 1234,
  "state": "online",
  "reason": "timer"
}
```

`light.on` and `light.brightness` are the members the dimmable `light` entity
of the example's entity set (`examples/common/smart_home_entities.h`) is discovered with (see
`hq_integration.h`, "The state document"); `uptime_ms` and `state`
belong to the uptime sensor and the online binary sensor. The document is
published on `hq/v1/<site_id>/<node_id>/state`; the availability messages
`online` / `offline` go to `hq/v1/<site_id>/<node_id>/availability`.

### Availability: birth message, clean shutdown and last will

The example never publishes the availability topic itself — the adapter owns it:

| Event | Who publishes `hq/v1/<site_id>/<node_id>/availability` | Payload |
| --- | --- | --- |
| the broker session comes up (and on every reconnect) | the adapter, as the birth message | `online`, retained, QoS 1 |
| the example stops cleanly (`hq_integration_deinit()`) | the adapter, before the MQTT DISCONNECT | `offline`, retained, QoS 1 |
| the example dies without a DISCONNECT (power cut, panic, `SIGKILL`) | the **broker**, through the registered last will | `offline`, retained, QoS 1 |

The last will is why Home Assistant shows the device unavailable immediately
after an unclean loss instead of waiting for its own availability timeout. The
adapter registers it (`mqtt_app_set_will()`) before the transport starts and
clears it on deinit, so a later session never inherits the topic. Both paths are
asserted against a real broker by
`hq_homeassistant_will_broker_tests` and `hq_homeassistant_mtls_broker_tests`
(`scripts/validate_broker_integration_tests.sh`).

Discovery documents (one per entity, published by the integration during init
and on every reconnect):

```text
homeassistant/light/<node_id>/light/config
homeassistant/sensor/<node_id>/uptime/config
homeassistant/binary_sensor/<node_id>/online/config
```

The `light` document is the dimmable default-schema light of Home Assistant: it
reads the state with `state_value_template` and the brightness with
`brightness_value_template` from the same state document, and it carries
`brightness_scale` = 100 (`SMART_HOME_BRIGHTNESS_MAX`, the entity's `level_max`), so Home
Assistant converts between its own 0..255 brightness and the device range.

Commands arrive on `hq/v1/<site_id>/<node_id>/cmd/<name>`; the example handles

| Command | Payload | Result topic |
| --- | --- | --- |
| `set_light` | `{"payload":"ON"}` / `{"payload":"OFF"}` (Home Assistant) or `{"on":true}` | `.../cmd/set_light/res` |
| `set_brightness` | `{"brightness":0..100}` | `.../cmd/set_brightness/res` |
| `get_state` | `{}` | `.../cmd/get_state/res` |
| `ping` | `{}` | `.../cmd/ping/res` |

A brightness of `0` switches the lamp off, any other value switches it on, and
a value outside `0..100` is rejected: the answer on `.../cmd/set_brightness/res`
carries `{"error":"brightness out of range",...}` and the lamp keeps its state
instead of applying a clamped value.

The discovery document leaves `on_command_type` at Home Assistant's default
(`last`, so the key is omitted rather than restated): turning the light on from
Home Assistant publishes `set_brightness` first and `set_light` last, so the lamp
ends up on at the requested brightness.

## Test

`examples/smart_home_ha/smart_home_ha_smoke_test.py` is registered as the
`smart_home_ha_smoke_test` CTest test (label `unit`). It starts the example with
a bounded run time and no broker and requires the banner, a clean shutdown and
no state publication before `ONLINE`.

The discovery wire format is verified by `tests/hq_homeassistant`
(`hq_homeassistant_discovery_tests` compares every discovery document with the
reference document of the Home Assistant format; `hq_homeassistant_tests`
drives the integration against the MQTT client double, including the on/off and
brightness command flow and the rejection of an out-of-bounds brightness). Both
run under `ctest -L unit`.

The broker-backed suites (`scripts/validate_broker_integration_tests.sh`, run by
the `thingsboard-posix` CI job) cover the same contracts on the wire:

| Suite | Broker | What it asserts |
| --- | --- | --- |
| `hq_homeassistant_broker_tests` | plaintext Mosquitto, `127.0.0.1:1889` | the discovery documents of the whole entity set, the on/off and brightness command flow with the answers on `.../cmd/<name>/res`, and the rejection of an out-of-bounds brightness |
| `hq_homeassistant_will_broker_tests` | plaintext Mosquitto, `127.0.0.1:1888` | the availability last will: an uncleanly killed adapter session makes the broker publish `offline` (retained), a clean `hq_integration_deinit()` publishes `offline` itself |
| `hq_homeassistant_mtls_broker_tests` | mutual-TLS Mosquitto, `127.0.0.1:8890` / `8891` | the verified mTLS composition of this README (discovery/state/availability on the wire, the will on an unclean kill) plus the negative cases: unknown client CA, hostname mismatch, plaintext against a TLS port |

A suite whose broker or certificates are unavailable prints the reason and
exits `77`, which the harness reports as NOT RUN — never as a pass.

To exercise the example against a real broker and a real Home Assistant
installation, run it with `HQ_SMART_HOME_HA_BROKER_URL` pointing at the broker
Home Assistant listens to; the device appears under the node id with a dimmable
light, an uptime sensor and an online binary sensor.
