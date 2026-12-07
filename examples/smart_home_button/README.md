# smart_home_button — smart-home (Wi-Fi) example

Minimal Wi-Fi smart-home device: it provisions itself through the HTTP captive
portal, connects to an MQTT broker, reports through the **ThingsBoard**
integration and publishes the state of a physical **button**. The application
lifecycle is driven by `hq_app_state` and the profile **network gates**.

The example is the reference image of the `smart_home_wifi` profile
(`defconfig/smart_home_wifi.defconfig`). It builds on ESP-IDF and on POSIX; on
POSIX the Wi-Fi link is simulated and the example is verified against a local
MQTT broker (see [Broker test](#broker-test)).

## What the example demonstrates

| Layer | Component | Use in the example |
| --- | --- | --- |
| core | `hq_osal` | tasks, time base, OTA slot and boot confirmation |
| core | `hq_storage` | littlefs storage partition (saved Wi-Fi credentials) |
| core | `hq_app_services` | `hq_app_state` lifecycle state machine and gates |
| hal | `hq_hal` | GPIO of the button (simulated on POSIX) |
| io | `hq_input` | `hq_button` debounce, press/release/long-press events |
| connectivity | `hq_wifi`, `hq_net` | Wi-Fi management behind the network service |
| connectivity | `hq_wifi_provisioning` | captive portal + automatic fallback controller |
| connectivity | `hq_mongoose`, `hq_mqtt` | HTTP/DNS engine and the MQTT client |
| integrations | `hq_thingsboard` | telemetry + server-side RPC through `hq_integration.h` |

The boot sequence is the documented one:

```
BOOT -> FILESYSTEM -> CONFIGURATION -> NETWORK -> (PROVISIONING) -> TLS -> SYNC -> ONLINE
```

* **FILESYSTEM** — the ESP image mounts the littlefs `storage` partition;
* **CONFIGURATION** — the product configuration is validated;
* **NETWORK** — waits for the Wi-Fi link (`hq_net`);
* **PROVISIONING** — entered while the portal is open (no usable saved
  credential); output off until a credential connects;
* **TLS** — waits for a ready MQTT/broker session;
* **SYNC** — the integration is ready for state publication;
* **ONLINE** — the button state is published and every button event is
  published as telemetry.

A gate the profile disables disappears from the sequence: the state machine
exposes only the stages the configuration enables.

## Required configuration

The example is built only when its complete stack is enabled. The reference
configuration is `defconfig/smart_home_wifi.defconfig`; the host build reuses
`defconfig/posix.defconfig`, which enables the same components.

### Profile symbols (`Kconfig` / defconfig)

| Symbol | Value | Why |
| --- | --- | --- |
| `CONFIG_HQ_PLATFORM_ESP` | `y` | ESP profile (on POSIX the host profile is used) |
| `CONFIG_HQ_OSAL` | `y` | base of every component |
| `CONFIG_HQ_STORAGE` | `y` | littlefs storage for Wi-Fi credentials |
| `CONFIG_HQ_APP_SERVICES` | `y` | `hq_app_state` |
| `CONFIG_HQ_HAL`, `CONFIG_HQ_INPUT` | `y` | button GPIO and `hq_button` |
| `CONFIG_HQ_WIFI` | `y` | Wi-Fi management |
| `CONFIG_HQ_MONGOOSE` | `y` | HTTP/DNS engine of the portal and MQTT backend |
| `CONFIG_HQ_NET`, `CONFIG_HQ_NET_WIFI` | `y` | network service + Wi-Fi backend |
| `CONFIG_HQ_WIFI_PROVISIONING` | `y` | captive portal |
| `CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK` | `y` | open the portal when no credential works |
| `CONFIG_HQ_MQTT`, `CONFIG_HQ_MQTT_BACKEND_MONGOOSE` | `y` | MQTT client |
| `CONFIG_HQ_INTEGRATION_THINGSBOARD` | `y` | exactly one integration (ThingsBoard) |
| `CONFIG_HQ_APP_GATE_NETWORK` | `y` | wait for the Wi-Fi link |
| `CONFIG_HQ_APP_GATE_PROVISIONING` | `y` | wait for the portal while no credential exists |
| `CONFIG_HQ_APP_GATE_TLS` | `y` | wait for a ready broker session |
| `CONFIG_HQ_APP_GATE_SYNC` | `y` | wait for the integration sync |

`CONFIG_HQ_THINGSBOARD` follows the integration choice; it does not have to be
set by hand. The integration gates require the components they wait for, so an
inconsistent combination fails at configuration time
(`scripts/validate_config.py`) rather than at link time.

### ESP-IDF settings (sdkconfig)

These are ESP-IDF symbols and live in `examples/smart_home_button/esp/sdkconfig.defaults`:

| Symbol | Value | Why |
| --- | --- | --- |
| `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` | `y` | OTA rollback: a freshly updated image is rolled back unless the application confirms it |
| `CONFIG_PARTITION_TABLE_CUSTOM` | `y` | custom table with two OTA slots |
| `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` | `"partitions.csv"` | the example partition table |
| `CONFIG_ESPTOOLPY_FLASHSIZE_4MB` | `y` | fits factory + `ota_0` + `ota_1` + `storage` |

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` is also recorded in
`defconfig/smart_home_wifi.defconfig` as the profile-level requirement; the
`sdkconfig.defaults` file is what applies it to the ESP-IDF build (the
hq_platform Kconfig generator only handles hq_platform symbols).
`partitions.csv` provides the two OTA application slots the rollback needs and
the littlefs `storage` partition.

The example calls `osal_ota_init()` during boot and confirms the running image
with `osal_ota_confirm_running_image()` only after `hq_app_state` reached
`ONLINE` (all gates passed). A crash or a failed gate before that point leaves
the image unconfirmed, so the bootloader rolls back.

### Provisioning access point

The provisioning AP identity is a runtime setting, not a hardware default. The
example sets it before the Wi-Fi manager starts:

```c
#define SMART_HOME_AP_NAME     "SmartHomeButton"
#define SMART_HOME_AP_PASSWORD "SmartHome123"
```

A product must replace both with its own identity (derived from model/serial)
and keep the password out of logs.

## Build

### POSIX (host)

```bash
cmake -B build \
  -DHQ_DEFCONFIG=defconfig/posix.defconfig \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build
./build/examples/bin/smart_home_button
```

### ESP-IDF

```bash
. $IDF_PATH/export.sh
idf.py -C examples/smart_home_button/esp build
idf.py -C examples/smart_home_button/esp -p /dev/ttyUSB0 flash monitor
```

The ESP project pins `defconfig/smart_home_wifi.defconfig`; the OTA partition
table and `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` come from the example's
`sdkconfig.defaults`. The profile is also built by `scripts/check_profiles.sh`
when `IDF_PATH` is set.

## Broker test

`examples/smart_home_button/smart_home_button_broker_test.py` is registered as
the `smart_home_button_broker_test` CTest test (label `unit`). It:

1. connects to the broker at `HQ_SMART_HOME_BROKER_URL`
   (default `mqtt://127.0.0.1:1883`) and subscribes to
   `v1/devices/me/telemetry`,
2. runs the example with a simulated button press and a bounded run time,
3. decodes the published telemetry and requires a `button` state whose
   `press_count` advanced past the initial publication.

When no broker is reachable the test prints `SKIP` and exits successfully — a
broker is external infrastructure ("if available") and is never counted as a
passed check. A reachable broker that does not receive the publication is a
failure. To run it manually against a local Mosquitto:

```bash
docker run -d --rm --name mosq -p 1883:1883 eclipse-mosquitto:2 \
  sh -c 'printf "listener 1883 0.0.0.0\nallow_anonymous true\n" \
         > /mosquitto/config/mosquitto.conf && mosquitto -c /mosquitto/config/mosquitto.conf'
HQ_SMART_HOME_BROKER_URL=mqtt://127.0.0.1:1883 \
  python3 examples/smart_home_button/smart_home_button_broker_test.py \
  build/examples/bin/smart_home_button
```

### Runtime knobs (host build)

| Variable | Default | Meaning |
| --- | --- | --- |
| `HQ_SMART_HOME_BROKER_URL` | `mqtt://127.0.0.1:1883` | broker endpoint |
| `HQ_SMART_HOME_ACCESS_TOKEN` | `smart_home_button_token` | ThingsBoard access token (MQTT user name and client id) |
| `HQ_SMART_HOME_RUN_MS` | `0` (forever) | exit after N ms (test harness) |
| `HQ_SMART_HOME_NETWORK_UP_MS` | `250` | simulated Wi-Fi link-up delay |
| `HQ_SMART_HOME_PRESS_AFTER_MS` | `0` (never) | simulated first button press |

On ESP the same defaults apply, with the broker URL from
`SMART_HOME_BROKER_URL` (`mqtt://127.0.0.1:1883` unless overridden at compile
time) and the button on GPIO 4, active low.

## Published state

Telemetry document (ThingsBoard `v1/devices/me/telemetry`):

```json
{
  "button": { "pressed": true, "press_count": 1, "last_event": "pressed" },
  "uptime_ms": 1234,
  "state": "online",
  "reason": "pressed"
}
```

The example also registers a server-side RPC handler (`hq_integration_on_command`)
for `get_state` and `ping`, so a ThingsBoard RPC round trip can be exercised
from the device page.
