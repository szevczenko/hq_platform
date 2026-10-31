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
tree but has no implementation yet (the Ethernet network backend) is rejected by
the stage check in `cmake/hq_components.cmake`; the test below still requires the
configure step to fail with its expected message.

| Test | Forbidden combination |
|------|-----------------------|
| `two_integrations.defconfig` | two options of the `HQ_INTEGRATION` choice |
| `two_integrations_non_thingsboard.defconfig` | `HQ_INTEGRATION_HOMEASSISTANT` + `HQ_INTEGRATION_NODERED` |
| `mqtt_without_net.defconfig` | `HQ_MQTT` without `HQ_NET` |
| `integration_without_mqtt.defconfig` | `HQ_INTEGRATION_THINGSBOARD` without `HQ_MQTT` |
| `provisioning_without_net_wifi.defconfig` | `HQ_WIFI_PROVISIONING` without `HQ_NET_WIFI` |
| `network_without_wifi.defconfig` | `HQ_NET` without any network backend |
| `eth_backend_without_wifi.defconfig` | `HQ_NET` reached through the Ethernet backend only (not implemented in this stage) |
| `gate_tls_without_mqtt.defconfig` | `HQ_APP_GATE_TLS` without `HQ_MQTT` |
| `gate_sync_without_integration.defconfig` | `HQ_APP_GATE_SYNC` without the integration (`HQ_THINGSBOARD`) |

Adding a test: add the defconfig with its `# expect:` lines; the script picks
it up automatically.
