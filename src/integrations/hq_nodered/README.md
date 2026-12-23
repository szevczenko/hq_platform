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
| `Kconfig` | component symbol `HQ_NODERED`, derived from the integration choice |

The component exports no header of its own: the contract is `hq_integration.h`,
the topic layout is the platform MQTT contract
(`contracts/mqtt.asyncapi.yaml`) and the consumer is the Node-RED package
(`nodered/`).

## State of the component

The component is a skeleton: it establishes the integration in the component
registry and in the `HQ_INTEGRATION` choice, but it does not speak to the
broker yet. Every operation of the contract that would need the session
answers `HQ_INTEGRATION_ERR_UNSUPPORTED`:

| Operation (`hq_integration.h`) | Result |
| --- | --- |
| `hq_integration_init()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_publish_state()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_publish_event()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_on_command()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_on_controller_heartbeat()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_add_child()` / `remove_child()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_set_child_online()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_publish_child_state()` / `publish_child_event()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_on_child_command()` | `HQ_INTEGRATION_ERR_UNSUPPORTED` |
| `hq_integration_status()` | `HQ_INTEGRATION_OK`: `OFFLINE`, not initialized, no handler, zero counters |
| `hq_integration_deinit()` | no-op (nothing was opened) |

`hq_integration_status()` is the one call that never needs the transport: it
rejects a NULL snapshot with `HQ_INTEGRATION_ERR_INVALID_ARGUMENT` and otherwise
reports the state of an integration that was never initialized, so an
application that queries the status of a Node-RED image gets a defined answer
instead of an error.

## Target mapping

The behaviour the component implements is the `hq/v1` contract of
`hq_integration.h` and `docs/ESCAPE_ROOM_POC.md` §5:

| Topic | Purpose |
| --- | --- |
| `hq/v1/<site_id>/<device_id>/meta` | device contract identity and entity instances (retained) |
| `hq/v1/<site_id>/<device_id>/availability` | `online` / `offline`, with the MQTT last will (retained) |
| `hq/v1/<site_id>/<device_id>/state` | the state document (retained) |
| `hq/v1/<site_id>/<device_id>/event/<entity>` | discrete entity events |
| `hq/v1/<site_id>/<device_id>/cmd/+` and `.../cmd/<name>/res` | commands and their results |
| `hq/v1/<site_id>/<room_id>/gm/heartbeat` | game-controller heartbeat (`hq_integration_on_controller_heartbeat()`) |

## Profile

`defconfig/posix_nodered.defconfig` is the host profile that selects this
integration: POSIX, the MQTT stack and `CONFIG_HQ_INTEGRATION_NODERED=y`. It
builds nothing but the platform stack and this component, and a configuration
that selects the integration without `HQ_MQTT` is rejected
(`tests/config_negative/nodered_without_mqtt.defconfig`).
