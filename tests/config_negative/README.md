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
drop the assignment silently.

| Test | Forbidden combination |
|------|-----------------------|
| `two_integrations.defconfig` | two options of the `HQ_INTEGRATION` choice |
| `two_integrations_non_thingsboard.defconfig` | `HQ_INTEGRATION_HOMEASSISTANT` + `HQ_INTEGRATION_NODERED` |
| `mqtt_without_net.defconfig` | `HQ_MQTT` without `HQ_NET` |
| `integration_without_mqtt.defconfig` | `HQ_INTEGRATION_THINGSBOARD` without `HQ_MQTT` |
| `provisioning_without_net_wifi.defconfig` | `HQ_WIFI_PROVISIONING` without `HQ_NET_WIFI` |

Adding a test: add the defconfig with its `# expect:` lines; the script picks
it up automatically.
