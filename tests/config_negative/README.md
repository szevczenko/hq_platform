# Negative configuration tests

Every `*.defconfig` in this directory is a configuration that **must not**
configure successfully. `scripts/check_profiles.sh` runs each of them through
the real CMake configuration step (`cmake -S . -B <tmp> -DHQ_DEFCONFIG=...`)
and requires:

1. the configuration to fail (non-zero exit status), and
2. the error output to contain every token listed on a `# expect:` line of the
   defconfig — normally the name of the offending symbol and of the dependency
   it is missing.

The validation itself lives in `scripts/validate_config.py` (called from
`cmake/configure.cmake`) and in the Kconfig dependency graph: the forbidden
combinations are expressed as `depends on` / `choice` there, and the validator
reports the reason a defconfig cannot be honoured instead of letting `genconfig`
drop the assignment silently. A combination that is well formed in the Kconfig
tree but has no implementation for the selected platform (the ESP-only Ethernet
network backend requested on POSIX) is rejected by the dependency itself; the
test below requires the configure step to fail with its expected message.

| Test | Forbidden combination |
|------|-----------------------|
| `two_integrations.defconfig` | two options of the `HQ_INTEGRATION` choice |
| `two_integrations_non_thingsboard.defconfig` | `HQ_INTEGRATION_HOMEASSISTANT` + `HQ_INTEGRATION_NODERED` |
| `mqtt_without_net.defconfig` | `HQ_MQTT` without `HQ_NET` |
| `integration_without_mqtt.defconfig` | `HQ_INTEGRATION_THINGSBOARD` without `HQ_MQTT` |
| `homeassistant_without_mqtt.defconfig` | `HQ_INTEGRATION_HOMEASSISTANT` without `HQ_MQTT` |
| `nodered_without_mqtt.defconfig` | `HQ_INTEGRATION_NODERED` without `HQ_MQTT` |
| `provisioning_without_net_wifi.defconfig` | `HQ_WIFI_PROVISIONING` without `HQ_NET_WIFI` |
| `network_without_wifi.defconfig` | `HQ_NET` without any network backend |
| `eth_backend_without_wifi.defconfig` | the ESP-only Ethernet backend requested on a POSIX profile |
| `escape_room_gateway_eth_only.defconfig` | POSIX gateway with `HQ_NET_ETH` as its only uplink; the ESP skeleton cannot be selected on the host |
| `gate_tls_without_mqtt.defconfig` | `HQ_APP_GATE_TLS` without `HQ_MQTT` |
| `gate_sync_without_integration.defconfig` | `HQ_APP_GATE_SYNC` without the integration (`HQ_THINGSBOARD`) |
| `can_service_without_hal_can.defconfig` | `HQ_CAN` (the CAN service) without `HQ_HAL_CAN` (the CAN HAL) |
| `j1939_without_can.defconfig` | `HQ_J1939` (the J1939 stack) without `HQ_CAN` (the CAN service) |
| `canopen_without_can.defconfig` | `HQ_CANOPEN` (CANopenNode) without `HQ_CAN` (the CAN service) |
| `mqtt_message_bound_too_small.defconfig` | `MQTT_APP_MESSAGE_MAX_LEN` below its documented minimum (512), so the message bound could not carry a discovery document |

The last two were added for the Kconfig surface of the Home
Assistant plan: `MQTT_APP_MESSAGE_MAX_LEN` is the only Kconfig symbol that plan
introduced (raised in lock-step with `HA_DISCOVERY_PAYLOAD_MAX_BYTES` for the
dimmable light document), and `homeassistant_without_mqtt.defconfig` mirrors the
existing ThingsBoard case for the second integration of the same choice.

Adding a test: add the defconfig with its `# expect:` lines; the script picks
it up automatically.
