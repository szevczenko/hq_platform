# 0002. Home Assistant product enablement: verified transport, last will, dimmable light

Date: 2026-12-09

## Status

Accepted (TASK-027 audit, TASK-028 decision checkpoint, **closed by TASK-035**).
The gap evidence is re-verified at `b8cee80` and the designs are approved:
**P1 option (a)**, **P2 yes**, **P3 yes**, **P4 deferred** — the decision record
with approver and date, and the scope it narrows, is in "Decision record
(TASK-028)".

**Closed.** G1 is closed by TASK-033, G2 by TASK-029/030 and G3 by TASK-031/032;
each gap section keeps its audit text and gained a "Closed by" block that quotes
the current code, so the evidence stays re-verifiable against the tree. The
closeout record — the revision the product pins, the run/not-run summary, the
deferred P4 decision and the `hq_led_lamp` re-pin instruction — is
"Closeout (TASK-035)" at the end of this record.

Scope of this record: evidence, design, decision and closeout. TASK-027 and
TASK-028 change no source file; the implementation lands in TASK-029 (will),
TASK-030 (HA will), TASK-031 (light component), TASK-032 (platform light
entity), TASK-033 (verified transport composition), TASK-034 (mTLS broker test)
and TASK-035 (closeout: documentation, negative configurations, CI, recorded
revision).

Audited revision: `b8cee80` (merge of `c52438e`, the TASK-027 plan commit);
the source tree is identical to the plan's evidence pin `0726ba9` — the only
file that changed between `0726ba9` and `b8cee80` is
`hq_led_lamp/docs/MIGRATION_PLAN.md`, so every line number below is valid at
both revisions.

## Context

`hq_led_lamp` (product plan TASK-500–TASK-517) migrates its lamp from the
ThingsBoard profile to the Home Assistant profile. The product already owns a
verified mTLS session through `components/mqtt_cfg` (`mqtt_cfg_apply()` →
`mqtt_config_apply_verified()`), and it publishes a state document with
`power`, `brightness`, `pwm_duty`, `connection_state` and `uptime_ms`, plus
the members the platform discovery templates read (`light.on`, `state`).

The platform adapter `hq_homeassistant` cannot host that product as it
stands. Three gaps block TASK-502 of the product plan. This ADR re-verifies
them against the working tree and fixes the design of each fix, so the
implementation tasks (TASK-029 onward) are mechanical.

## Gap evidence (re-verified at `b8cee80` / `0726ba9`)

> **Implementation status.** G1 is closed by TASK-033, G2 by TASK-029/030 and
> G3 by TASK-031/032; each gap section keeps its audit text and gains a
> "Closed by" block that quotes the current code, so the evidence stays
> re-verifiable against the tree.

### G1 — `hq_integration_init()` clobbers the verified transport config

*At the audited revision* `src/integrations/hq_homeassistant/ha_integration.c`
had the defect below; the "Closed by TASK-033" block at the end of this
section quotes the code that replaced it.

`hq_integration_init()` (line 549 at the audit) validated the endpoint scheme
(`endpoint_is_supported()`, `mqtt://` and `mqtts://` only) and then configured
the broker session by writing `MQTT_CONFIG_VALUE_ADDRESS`, `_CLIENT_ID`,
`_USERNAME`, `_PASSWORD` and `_SSL` directly into `mqtt_config` - the raw
setter path, with no TLS material and no configuration-owner validation
callback.

* Those were *all* the transport values it wrote. A case-insensitive search
  of the file for `CERT`, `CLIENT_KEY`, `ca_path`, `apply_verified` and
  `validation_callback` returned **no match**: the adapter never called
  `mqtt_config_apply_verified()`, never called
  `mqtt_app_set_config_validation_callback()` (registered only by the verified
  apply inside `mqtt_config.c`), and never touched `MQTT_CONFIG_VALUE_CERT`,
  `_CLIENT_CERT` or `_CLIENT_KEY`.

Consequences for a verified-transport product (exactly `hq_led_lamp`'s
`mqtt_cfg`):

1. `mqtt_config_init()` is idempotent (`mqtt_config.c`: it returns early when
   `config_initialized` is set), so it does *not* clear the CA/
   client-cert/client-key entries that a prior `mqtt_config_apply_verified()`
   installed. The adapter then overwrote `ADDRESS`, `CLIENT_ID`, `USERNAME`,
   `PASSWORD` and `SSL` with its own values, while the verified snapshot
   (`verified_config_state_t`) kept the values of the apply. Whether the
   snapshot survived was therefore decided by values the *product* could not
   pass through the integration contract:
   `mqtt_config_verified_is_current()` requires `SSL == true` (so any
   `mqtt://` endpoint breaks it), the exact same `address` and `client_id` as
   the apply, and the exact CA/client-cert/client-key sources and PEM text. A
   product whose `mqtt_cfg` client id or address differed from
   `integration_id`/`endpoint`, or that reached the adapter with a plaintext
   endpoint, silently lost the verified session.
2. The gate itself stayed registered once a snapshot was no longer current:
   the next apply-config reconnect hit `verified_candidate_matches()` → false →
   `MQTT_CONNECT_FAILURE_REASON_CONFIG_REJECTED` (the fail-closed path
   documented in `mqtt_app.h` and tested in
   `tests/mqtt/mqtt_safety_gate_test.c`). The device stopped reconnecting, and
   the only recovery was a fresh `mqtt_config_apply_verified()` from the
   product — which the adapter's init had no way to trigger.
3. On a product that applied the verified config *after* init (the order
   `mqtt_cfg` would use if it started after the integration), the adapter's
   `mqtts://` branch set `SSL` without a CA. `mqtt_config_apply_verified()`
   rejects a CA-less apply (`MQTT_VERIFIED_CONFIG_INVALID`), so the connect
   either failed or — for the plain `mqtts://` endpoint the adapter accepted —
   ran without a pinned trust anchor: `backend_apply_tls()` passed no `ca`
   (`backends/mongoose/mqtt_backend_mongoose.c`) and the mbedTLS backend then
   selected `MBEDTLS_SSL_VERIFY_OPTIONAL` / `_VERIFY_NONE` whenever
   `opts->ca.len == 0` (`hq_mongoose/mongoose.c`), i.e. the session was not
   certificate-verified even though it looked encrypted.
4. A consumer that simply passed `mqtts://` got an **unverified** TLS session:
   nothing in the contract forced a CA, and `MQTT_CONFIG_VALUE_SKIP_VERIFY` was
   never written by the adapter — it was whatever `mqtt.json` said.

So "the product owns a verified mTLS session and the adapter keeps it" was not
expressible with the audited `hq_integration_config_t`: the struct had
`endpoint`, `integration_id`, `credential`, `device_name`, `site_id`,
`keepalive_sec` only.

Refinement of the plan's wording: the plan calls the gap "a `mqtt_config_init()`
clobber" and says the TLS material would be "silently dropped". Verified
against the tree, `mqtt_config_init()` does **not** drop the installed CA/cert/
key entries (it is a no-op after the first call), and the CA path an external
apply installed even survives an `mqtts://` init — but the *verified snapshot*
and therefore the verification guarantee, the reconnect gate and the
`mqtt_config_get_verified_server_url()` answer are lost exactly as described in
points 1–2, and a plain `mqtts://` init installs no CA at all (points 3–4).
The gap is therefore real and it is a verification gap rather than only a
"material disappeared" gap; the fix in P1 closes both.

**Closed by TASK-033.** The raw setter block quoted above no longer exists in
`hq_integration_init()`; the broker session is configured by
`configure_transport()` (`ha_integration.c`), which

* keeps the setter sequence only for an `mqtt://` endpoint - and adds
  `mqtt_config_invalidate_verified()` in front of it, so a plaintext session
  can neither inherit nor leave behind a stale verified snapshot and its
  fail-closed gate;
* routes an `mqtts://` endpoint through `mqtt_config_apply_verified()` with the
  `ca_path`/`client_cert_path`/`client_key_path` of the configuration, which
  turns TLS on, clears skip-verify, resolves the PEM material and registers the
  configuration-owner gate (`verified_config_gate()` in `mqtt_config.c`), so
  every reconnect is re-validated against that same snapshot;
* maps a rejected apply to `HQ_INTEGRATION_ERR_INVALID_ARGUMENT` (bad or
  unreadable material) or `HQ_INTEGRATION_ERR_TRANSPORT` (transport refusal)
  and aborts init after `reset_state()`, leaving nothing registered.

The shape of the TLS branch is:

```c
	memset(&verified, 0, sizeof(verified));
	verified.address = s_integration.endpoint;
	verified.client_id = s_integration.integration_id;
	verified.username = s_integration.integration_id;
	verified.password = s_integration.credential;
	verified.ca_path = s_integration.ca_path;
	verified.client_cert_path = ...;   /* NULL when absent */
	verified.client_key_path = ...;    /* NULL when absent */

	status = mqtt_config_apply_verified(&verified);
	if (status == MQTT_VERIFIED_CONFIG_OK) {
		s_integration.verified_applied = true;
		return HQ_INTEGRATION_OK;
	}
```

The three TLS fields and the endpoint/TLS matrix (`mqtts://` requires a CA, a
half-specified client identity is refused, TLS material on `mqtt://` is refused)
are documented in `hq_integration.h` ("Verified TLS transport"); the contract
gains no `skip_verify`-like knob. `hq_integration_deinit()` releases the snapshot
it applied (`mqtt_config_invalidate_verified()`), so a later session starts from
its own configuration.

### G2 — no broker last will anywhere in `hq_mqtt`

* `grep -niE 'will_(topic|payload|qos|retain)|lwt' src/connectivity/hq_mqtt`
  yields **nothing**; the word "will" does not appear in
  `include/mqtt_app.h`, `private/mqtt_backend.h`, `mqtt_app.c` or
  `backends/mongoose/mqtt_backend_mongoose.c` at all.
* `hq_mqtt_backend_connect_opts_t` (`private/mqtt_backend.h:82–93`) has
  `address`, `client_id`, `username`, `password`, `keepalive_sec`,
  `clean_session`, `tls_skip_verify`, `tls_ca_pem`, `tls_client_cert_pem`,
  `tls_client_key_pem` — no will.
* `mqtt_connect()` (`mqtt_app.c:642–705`) fills exactly those fields
  (lines 683–693) and never sets `connect_opts.topic`/`.message`/`.retain`.
* `hq_mqtt_backend_connect()` (`mqtt_backend_mongoose.c:284–316`) fills
  `mg_mqtt_opts` with `user`, `pass`, `client_id`, `keepalive`, `clean`
  (lines 299–304). `mg_mqtt_login()` (vendored `hq_mongoose/mongoose.c:7534`)
  *does* support a will — it adds `MQTT_HAS_WILL` when `opts->topic.len > 0`
  and `MQTT_WILL_RETAIN` when `opts->retain` — so the capability exists in
  the backend and is simply never used. Note the vendored server does not
  parse will fields out of a CONNECT
  (`struct mg_mqtt_message` exposes only PUBLISH data), which matters for
  the test harness below.
* The adapter states the gap itself: `ha_integration.c:70–80`
  ("The MQTT client has no broker last will (yet) … best-effort until the
  client configures a last will") and bounds its clean-shutdown flush with
  `HA_OFFLINE_FLUSH_MS` (100 ms, line 80, used at 662).

Consequence: an unclean loss (power cut, panic, RF loss without FIN) leaves
`hq/v1/<site>/<id>/availability` at `online` until Home Assistant's own
availability timeout, which the contract `contracts/mqtt.asyncapi.yaml`
(lines 55–70) already describes as an LWT channel
("Last-will and birth message … `offline` from the broker when the session
drops", `x-hq-retained: true`, `x-hq-qos: 1`).

### G3 — no dimmable `light` entity

* `src/integrations/hq_homeassistant/include/ha_discovery.h`:

  ```
  121: typedef enum ha_discovery_component {
  122:   HA_DISCOVERY_COMPONENT_BINARY_SENSOR = 0,
  123:   HA_DISCOVERY_COMPONENT_SENSOR,
  124:   HA_DISCOVERY_COMPONENT_SWITCH
  125: } ha_discovery_component_t;
  ```

  and `ha_discovery_entity_t` (lines 135–176) carries `object_id`, `name`,
  `component`, `value_template`, `unit_of_measurement`, `device_class`,
  `state_class`, `command`, `command_template`, `payload_on`, `payload_off`,
  `state_on`, `state_off` — **no brightness/template/scale fields**.
  `ha_discovery_component_name()` (`ha_discovery.c:232–244`) and
  `add_component_keys()` (`ha_discovery.c:182–226`) switch on the three
  members only; an unknown component is rejected
  (`ha_discovery.c:326–335`: `ha_discovery_component_name(...) == NULL` →
  `HA_DISCOVERY_ERR_INVALID_ARGUMENT`).
* The adapter entity set `s_entities[]` (`ha_integration.c:109–135`,
  `HA_ENTITY_COUNT` at line 137) is `light` (as a **switch**, value template
  `{{ 'ON' if value_json.light.on else 'OFF' }}`, command `set_light`),
  `uptime` (sensor on `uptime_ms`) and `online` (binary sensor on `state`).
  Nothing reads or commands `light.brightness`.

Consequence: a dimmable lamp cannot be represented; the product's
`brightness` member is undiscoverable and uncommandable in HA (product plan
D2 option (b) is the feature-loss fallback this gap would force).

## Decisions

### P1 — verified-transport composition (G1) — *approved: option (a)*

**Approved design (a): optional TLS material in `hq_integration_config_t`,
applied through the verified path.** Options (b) and (c) were rejected in
TASK-028 (see "Decision record (TASK-028)"); they are not implemented.

`hq_integration.h` gains three optional, caller-owned, bounded strings with
the same ownership rules as the existing fields (copied during init, the
struct may die with init):

| Field | Type | Meaning |
| --- | --- | --- |
| `ca_path` | `const char *` | PEM CA bundle path; required for `mqtts://`, must be `NULL`/empty for `mqtt://` |
| `client_cert_path` | `const char *` | client certificate path (mTLS); optional, requires `client_key_path` |
| `client_key_path` | `const char *` | client key path (mTLS); optional, requires `client_cert_path` |

Rules (all of them land in TASK-033):

1. `mqtt://` endpoints keep the current behaviour byte-for-byte: the raw
   setter sequence stays for them, and passing any of the three fields is
   rejected with `HQ_INTEGRATION_ERR_INVALID_ARGUMENT` (a TLS path on a
   plaintext endpoint is a misconfiguration, not a no-op).
2. `mqtts://` endpoints are only accepted with `ca_path` set; missing CA is
   `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`. This closes the "unverified TLS"
   hole of G1.4. The contract gains no `skip_verify` field — the HA adapter
   never lowers verification, and the verified apply path cannot express it
   (`mqtt_config_apply_verified()` writes `skip_verify = false`,
   `mqtt_config.c:704`).
3. `mqtts://` init builds a `mqtt_verified_config_t`
   (`mqtt_config.h:47–55`: `address`, `client_id`, `username`, `password`,
   `ca_path`, `client_cert_path`, `client_key_path`) from the config and
   calls `mqtt_config_apply_verified()`:
   * `MQTT_VERIFIED_CONFIG_OK` → continue init;
   * `MQTT_VERIFIED_CONFIG_INVALID` / `_CA_ERROR` / `_CLIENT_CERT_ERROR` /
     `_APPLY_ERROR` → map to `HQ_INTEGRATION_ERR_INVALID_ARGUMENT` (invalid
     material) or `HQ_INTEGRATION_ERR_TRANSPORT` (apply) and abort init with
     `reset_state()`; nothing is registered.
   The adapter no longer calls `mqtt_config_init()` + `mqtt_config_set_*`
   on this path. `mqtt_config_apply_verified()` already registers the
   configuration-owner validation callback (`mqtt_config.c:752`,
   `verified_config_gate()` at 656–659), so every later reconnect is
   re-validated against the same snapshot — that is requirement 3 of
   TASK-033 ("register the configuration-owner validation callback") and it
   needs no second registration in the HA component.
4. A second `hq_integration_init()` after an external verified apply
   (`mqtt_cfg` applying first, then the integration) is *not* covered by
   option (a): the adapter's own apply overwrites the external snapshot.
   The supported composition is that the adapter is the single owner of the
   `mqtt_config` snapshot and receives the material through its own config —
   which is what the product does (it resolves the `/cert` paths and passes
   them to `hq_integration_init()`). Option (b) ("external transport owner"
   mode) was rejected in TASK-028: it would add a second, exclusive
   ownership state to a contract whose documented model is "one integration
   per image, the integration owns the session" (`hq_integration.h`, "One
   integration per image"), and the product's `mqtt_cfg` composition needs
   only the material, not the ownership. TASK-028 also rejected (c) — (a)
   plus that second mode — as unnecessary. Consequence recorded in the
   decision: the two-owners scenario becomes a documented, rejected
   composition rather than a test target (see "Scope narrowed by the
   approvals", TASK-033).
5. `keepalive_sec`, `integration_id`→`client_id`, `credential`→`password`
   and the username rule (`integration_id`, unchanged) are preserved on both
   paths, so TASK-033 keeps "no behaviour regression for `mqtt://`".

Not in the contract: raw PEM strings, certificate stores, a
`skip_verify`-like knob, or a second transport policy. The product's
`/cert/...` path form is validated by `mqtt_config` itself
(`verified_cert_path()`, `mqtt_config.c:595–599`: must start with `/cert/`,
no `..`), so the adapter does not duplicate that policy.

### P2 — last will (G2) — *approved: do it*

**Approved design: a bounded, optional will description on `mqtt_app`, used by
the HA adapter for the availability topic.**

1. `mqtt_app.h` gains

   ```c
   #define MQTT_APP_WILL_TOPIC_MAX_LEN   256u   /* MQTT_APP_TOPIC_MAX_LEN */
   #define MQTT_APP_WILL_PAYLOAD_MAX_LEN 128u

   typedef struct {
       const char *topic;      /* required, non-empty */
       const char *payload;    /* required, may be empty */
       int qos;                /* 0 or 1, like mqtt_app_post_data() */
       bool retain;            /* retained availability needs true */
   } mqtt_will_t;

   bool mqtt_app_set_will(const mqtt_will_t *will);  /* NULL clears */
   ```

   Semantics (documented in the header, following the existing
   configuration-owner pattern of `mqtt_app_set_config_validation_callback()`
   and `mqtt_app_set_safety_callbacks()`):
   * copies the strings into owned, bounded buffers; rejects an oversized
     topic/payload and a QoS other than 0/1 (`false`, no partial state);
   * legal before `mqtt_app_init()` and while the transport is stopped; it
     sets no state on the live session — the will is a CONNECT property, so it
     takes effect on the next connect and is never applied retroactively to a
     live session (documented in the header rather than silently delayed);
   * thread-safe and idempotent; a later call replaces or clears the whole
     will, so an integration can never inherit another owner's will;
   * the will is a session property of the MQTT consumer, **not**
     broker configuration: it stays out of `mqtt_config` and out of
     `mqtt_config_snapshot_t` (TASK-029 requirement), so the verified-TLS
     gate keeps comparing exactly what it compares today.
2. `private/mqtt_backend.h`: `hq_mqtt_backend_connect_opts_t` gains

   ```c
   const char *will_topic;    /* NULL/empty: no will in CONNECT */
   const char *will_payload;
   int will_qos;
   bool will_retain;
   ```

   borrowed for the session lifetime, like every other pointer there.
3. `mqtt_app.c` `mqtt_connect()` copies the stored will into the opts; no
   will means `will_topic = NULL` and byte-identical wire behaviour to
   today (TASK-029 DoD). The will is *not* part of the gated candidate: the
   apply-config snapshot stays unchanged.
4. `backends/mongoose/mqtt_backend_mongoose.c`
   `hq_mqtt_backend_connect()` sets `connect_opts.topic`,
   `.message`, `.qos` and `.retain` when `will_topic` is non-empty. The
   vendored `mg_mqtt_login()` already emits the will (topic/message/QoS
   flags from `opts->qos`, `MQTT_WILL_RETAIN` from `opts->retain`,
   `mongoose.c:7545–7595`), so no vendored change is needed.
5. Clean shutdown must not fire the will: `handle_cmd_shutdown()`
   (`mqtt_app.c:948–954`) sends an MQTT DISCONNECT via
   `mqtt_disconnect_internal(false)` → `hq_mqtt_backend_disconnect()`
   (`mqtt_app.c:780`), which is exactly the spec-defined "will is not
   published" path. `mqtt_app_deinit()` keeps doing that; TASK-029 pins it
   with a test.

**HA semantics (TASK-030):** the adapter registers, in
`hq_integration_init()` before `mqtt_app_init()`,

```
topic   = s_integration.availability_topic   (hq/v1/<site>/<id>/availability)
payload = "offline"                          (HA_AVAILABILITY_OFFLINE)
qos     = HA_PUBLISH_QOS (1)                 (contract x-hq-qos: 1)
retain  = true                               (contract x-hq-retained: true)
```

and clears it in `hq_integration_deinit()` (`mqtt_app_set_will(NULL)` after
the explicit `offline` publication and before `mqtt_app_deinit()`, so a
later `mqtt_app_init()` of another image cannot inherit it — the
"silent inheritance" clause of TASK-029). The clean path is unchanged:
`hq_integration_deinit()` still publishes `offline` itself
(`ha_integration.c:655–667`) and the will is not sent on a DISCONNECT. The
`HA_OFFLINE_FLUSH_MS` comment (lines 70–80) is rewritten to the new
contract; the flush window itself stays (it bounds a queued publication, not
the will).

The will topic/payload must equal what the discovery documents advertise
(`availability_topic`, with HA's defaults `online`/`offline` — see the
"omit Home Assistant defaults" rule of `ha_discovery.h:296–312` and the
`payload_available`/`payload_not_available` defaults of `ha_discovery.c`),
which is the DoD of TASK-030.

### P3 — dimmable light (G3) — *approved: do it*

**Approved design: `HA_DISCOVERY_COMPONENT_LIGHT` in the pure-logic builder
plus a light entity in the platform entity set.**

Home Assistant documents the MQTT light in three schemas (`default`, `json`,
`template`). The platform uses the **default schema**, because it keeps the
per-entity contract of `ha_discovery.h` intact: state and brightness are read
from the *same* state document (`hq/v1/<site>/<id>/state`) with value
templates, and every command stays on `hq/v1/<site>/<id>/cmd/<name>`. The
`json` schema would need a differently shaped payload on the shared state
topic, and the `template` schema would replace the state/brightness value
templates with free-form command templates — both break the documented
"one state document, one command namespace" contract.

The keys below are the ones Home Assistant documents for the default schema
(<https://www.home-assistant.io/integrations/light.mqtt/>, "Default schema —
Configuration"; verified against `homeassistant/components/mqtt/light/
schema_basic.py` of the current HA `dev` branch):

| HA key | Type / default | Platform value |
| --- | --- | --- |
| `state_topic` | string | `hq/v1/<site>/<id>/state` (unchanged) |
| `state_value_template` | template | `{{ 'ON' if value_json.light.on else 'OFF' }}` |
| `command_topic` | string, required | `hq/v1/<site>/<id>/cmd/set_light` (payload `ON`/`OFF`) |
| `payload_on` / `payload_off` | string, default `ON` / `OFF` | omitted (HA default) |
| `brightness_state_topic` | string | `hq/v1/<site>/<id>/state` (same document) |
| `brightness_value_template` | template | `{{ value_json.light.brightness }}` |
| `brightness_command_topic` | string | `hq/v1/<site>/<id>/cmd/set_brightness` |
| `brightness_command_template` | template (`value` = 1..`brightness_scale`) | `{"brightness": {{ value }}}` |
| `on_command_type` | `first` / `last` / `brightness`, default `last` | `last` |
| `brightness_scale` | int ≥ 1, default `255` | `100` (product `LAMP_BRIGHTNESS_MAX`) |
| `availability_topic`, `device`, `unique_id`, `name` | unchanged | as today |

Field design in `ha_discovery_entity_t` (all optional, all omitted when
NULL/empty, all bounded by the raised `HA_DISCOVERY_PAYLOAD_MAX_BYTES`
budget — see "Payload budget" below):

```c
const char *brightness_value_template;   /* light.brightness */
const char *brightness_command;          /* <name> of cmd/<name> */
const char *brightness_command_template; /* {"brightness": {{ value }}} */
const char *on_command_type;             /* "last" (or first/brightness) */
int brightness_scale;                    /* 0 = HA default 255, else >= 1 */
```

Semantics fixed by the design:

1. `ha_discovery_component_name(HA_DISCOVERY_COMPONENT_LIGHT)` returns
   `"light"`; the discovery topic becomes
   `homeassistant/light/<node_id>/<object_id>/config`.
2. `add_component_keys()` for a `light` requires `command` (like a switch),
   builds `command_topic`, and adds `brightness_*`/`on_command_type`/
   `brightness_scale` only when supplied. A `light` without
   `brightness_command` is a valid on/off light (no brightness keys).
3. A `light` description requires `brightness_value_template` when
   `brightness_command` is given (and vice versa). Home Assistant silently
   switches brightness to optimistic mode when a `brightness_command_topic`
   has no `brightness_state_topic` (`schema_basic.py`:
   `_optimistic_brightness = optimistic or (brightness_command_topic is not
   None and brightness_state_topic is None) or …`), which would make the UI
   show a brightness it never confirmed; the builder therefore rejects the
   half-specified pair with `HA_DISCOVERY_ERR_INVALID_ARGUMENT` instead of
   discovering a light that lies about its state.
4. `brightness_scale = 0` means "use HA's default" and is omitted from the
   document (the builder keeps the "omit defaults" rule); a non-zero value
   is validated to `1..65535` (HA requires `≥ 1`).
5. `on_command_type` is validated against the three documented values; it is
   emitted only when it differs from HA's default `last`.
6. The existing entities are untouched (`switch`, `sensor`,
   `binary_sensor` documents stay byte-identical) and the availability
   configuration is shared, not duplicated.
7. `state_value_template` (not `value_template`) is the HA **light** key
   name; the switch/sensor key `value_template` stays as it is for those
   components. The builder emits the component's documented key.
8. **Brightness units.** With `brightness_scale = 100` Home Assistant
   converts between its own 0..255 brightness and the device scale in both
   directions (`percent_bright = device_value / brightness_scale`, and
   `device_brightness = max(round(brightness / 255 * brightness_scale), 1)`
   for a command — `schema_basic.py`). The state document member
   `light.brightness` is therefore the device value on `0..brightness_scale`
   (0..100 for the platform lamp), which is exactly the product's
   `brightness` range (`LAMP_BRIGHTNESS_MAX = 100`), and the command payload
   `{"brightness": N}` carries the same 0..100 scale. TASK-032 documents that
   in `hq_integration.h` and validates the range; a brightness of 0 means
   "off" for HA.
9. **`on_command_type = last`.** Turning the light on from Home Assistant
   publishes the brightness command first and then `payload_on` on
   `command_topic`, so the device sees `set_brightness` before `set_light`;
   turning it off publishes only `payload_off` on `command_topic`. Both
   commands are already delivered to the product's single
   `hq_integration_on_command()` handler with the existing response
   semantics (TASK-032 keeps the adapter thin — it does no brightness
   policy of its own, the product owns the lamp).

**Payload budget.** `HA_DISCOVERY_PAYLOAD_MAX_BYTES` is 512
(`ha_discovery.h:86`) and `mqtt_app_post_data()` rejects any message ≥
`MQTT_APP_MESSAGE_MAX_LEN` = 512 (`mqtt_app.c:29`, 1516–1540). Measured
(unformatted JSON, size with NUL; the current switch document and topic with
the real builder, the light document with the same cJSON calls the builder
will make, every proposed key present — the worst case) the documents are:

| Document | `lamp01` ("Lamp") | `smart_home_ha` ("Smart Home HA") | contract-max ids (`integration_id`/`device_name` 64/64) |
| --- | --- | --- | --- |
| current `switch` light | 367 B | 411 B | 717 B |
| light, all proposed keys | 670 B | 728 B | 1136 B |
| light, without `brightness_command_template` | 608 B | 666 B | 1074 B |
| light, leanest dimmable (no command template, no scale, no `on_command_type`) | 560 B | 618 B | 1026 B |
| light, no brightness keys at all (on/off only) | 373 B | 417 B | 723 B |

So even the leanest dimmable default-schema light document exceeds one
512-byte MQTT message of the platform client, and the worst case over the
contract bounds (`integration_id` and `device_name` are both limited to 64
characters — `HQ_INTEGRATION_ID_MAX_LEN`, `HQ_INTEGRATION_NAME_MAX_LEN`) is
1136 B. Every document grows by one byte per device-name character plus one
byte per `node_id` character *per place the id appears*: 5 places
(`unique_id`, `state_topic`, `availability_topic`, `command_topic`, the
device identifier) for a switch or an on/off-only light, 7 with the two
brightness topics. Measured with the real builder, the current switch
document stops fitting 512 B once the node id reaches 24 characters with the
contract-maximum 64-character device name (23 characters still fit at exactly
512 B including the NUL), so the bound is already tight for today's entity
set.

The design therefore raises the documented bound as the plan allows ("raise
the documented bound only if a test proves the minimal light document does
not fit"):

* TASK-031 raises `HA_DISCOVERY_PAYLOAD_MAX_BYTES` to `1536` (above the
  1136 B contract-maximum worst case measured above) and, in lock-step,
  `MQTT_APP_MESSAGE_MAX_LEN` in `mqtt_app.c` (a `Kconfig` symbol, e.g.
  `MQTT_APP_MESSAGE_MAX_LEN` default 1536, so a profile can keep a smaller
  buffer for RAM-constrained images), because a discovery document that no
  publication can carry is not publishable. The larger `mqtt_cmd_t` entry
  multiplies through `COMMAND_QUEUE_SIZE` (8) and the two
  `MQTT_APP_MESSAGE_MAX_LEN` buffers of `mqtt_state_t`
  (`mqtt_app.c:29`, 48–49, 65–68, 1265–1268); the RAM delta is part of
  TASK-031's review.
* `tests/hq_homeassistant/ha_discovery_test.c:test_payload_fits_the_transport_limit`
  is extended to build the *worst-case* light document (every optional key,
  the contract-maximum `node_id`/`device_name`) and assert it fits the raised
  bound minus the NUL, mirroring the existing check.
* The measured numbers above become the upper-bound assertion of that test.

Rejected alternatives: the `json` light schema (payload-shape break), the
`template` light schema (free-form command templates instead of the
`cmd/<name>` namespace), two entities (a `switch` plus a `number` for
brightness) — HA would show two controls for one lamp and lose the combined
`light` semantics (`on_command_type`, optimistic handling, colour modes)
that TASK-032's command flow is specified against.

**Entity set (TASK-032).** `s_entities[]` describes `light` as
`HA_DISCOVERY_COMPONENT_LIGHT` (the `switch` description goes away), so the
state document keeps its shape `{"light":{"on":…,"brightness":…}, …}` and the
product keeps publishing `light.on` / `light.brightness`. The adapter's
command dispatch already forwards any `cmd/<name>` payload as a JSON object
(`normalize_payload()`, `ha_integration.c:374–410`) and answers on
`.../cmd/<name>/res` (`ha_integration.c:486–502`), so `set_brightness` needs
no new transport code: the product's handler validates `brightness` against
its own range and the response carries the rejection. The adapter documents
the two members it now requires in `hq_integration.h` ("publish_state") and
in the `smart_home_ha` example.

### P4 — OTA for the HA profile — *approved: deferred*

The HA profile has no OTA *trigger*: the ThingsBoard path (`tb_ota_manager`,
inside `src/integrations/hq_thingsboard`) needs a ThingsBoard session and is
therefore absent from the HA profile, while the platform's transport
`hq_ota_http` *is* compiled in (`CONFIG_HQ_OTA_HTTP`, `default y` in
`src/connectivity/hq_ota_http/Kconfig`, and present in the generated config of
the `smart_home_ha` profile) but has no caller outside its own tests:
`hq_ota_http_download()` is invoked only from `tests/hq_ota_http`. This ADR
records the decision as **approved as deferred, out of scope of
TASK-027–TASK-035**:

* Owner: the product plan — `hq_led_lamp` decision **D3** (product tasks,
  "OTA under the HA profile", default proposal (c) defer with a documented
  manual OTA, decided after HIL). D3 was still open at TASK-028; it owns this
  platform decision, so P4 is approved as "defer" but its *outcome* stays
  open until D3 closes (see "Decision record (TASK-028)").
* Platform follow-up: none until D3 asks for one. If D3 selects option (a)
  (`HQ_OTA_HTTP` in the HA profile), it becomes a new platform task in the
  product plan's next revision — not a silent scope extension of this plan.
* Invariant that holds meanwhile: `osal_ota` boot confirmation (L5) is
  retained in every profile, `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` stays
  in all `sdkconfig.defaults*`, and a manual `idf.py flash` is the
  documented path (product TASK-507).

## Decision record (TASK-028)

Approval checkpoint of the four decisions that block TASK-029 onward. The
approver is the project owner (`hq_led_lamp` / `hq_platform`), recorded here
by role and name; the date is the TASK-028 checkpoint. No decision was
approved with a deviation from its proposed default, and no option was left
open for P1–P3.

Approval basis: the owner released TASK-028 for execution with the defaults
recorded in the plan's "Decisions requiring approval" section and in the
TASK-027 design sections unamended, so each approved option below is the
plan's default proposal and not an alternative chosen here. The record is
written by the TASK-028 agent on the owner's behalf (the commit carries
`Co-authored-by: openhands`), which is why the approver is named with an
explicit role and the basis is stated: a later reader must be able to tell an
approval given by the owner from one inferred by an automation. If the owner
wants a different option, this table is amended in a follow-up commit and the
affected task is re-scoped before it starts — TASK-029 (P2) is the first task
that depends on these rows.

| ID | Question | Approved option | Approver | Date | Status |
| --- | --- | --- | --- | --- | --- |
| P1 | Verified-transport composition (G1) | **(a)** optional TLS material in `hq_integration_config_t`, applied through `mqtt_config_apply_verified()`; (b) "external transport owner" mode rejected, (c) "both" rejected | Dmytro Shevchenko (project owner) | 2026-12-09 | **approved** |
| P2 | Broker last will (G2) | **do it** — `mqtt_app` will support + HA adapter uses it for the availability topic | Dmytro Shevchenko (project owner) | 2026-12-09 | **approved** |
| P3 | Dimmable `light` entity (G3) | **do it in the platform** — `HA_DISCOVERY_COMPONENT_LIGHT` + platform entity set; product keeps `light.on`/`light.brightness` | Dmytro Shevchenko (project owner) | 2026-12-09 | **approved** |
| P4 | OTA for the HA profile | **defer** — out of scope of TASK-027–TASK-035; the *outcome* is owned by the product decision D3 (whose option is still open) | Dmytro Shevchenko (project owner) | 2026-12-09 | **approved as deferred; outcome open, owner product D3** |

Consequences of the approvals for the task graph:

| Decision | Blocks | Blocking scope (what could not start without it) |
| --- | --- | --- |
| P1 → (a) | TASK-033, TASK-034 | the verified-TLS contract shape in `hq_integration.h` and the mTLS end-to-end test that exercises it |
| P2 → do it | TASK-029, TASK-030 (and the TASK-034 will observation) | the `mqtt_app` will API and the HA availability will |
| P3 → do it | TASK-031, TASK-032 (and the TASK-034 discovery/command assertions) | the `light` component/entity set and the discovery payload budget |
| P4 → defer | nothing in this plan | the HA profile's OTA trigger only; the outcome is owned by product D3 |

* TASK-029–TASK-035 are **unblocked**; P1–P3 each have a decided option, so
  no task has to carry an unresolved design question.
* P4 blocks nothing in this plan. It stays open as an *outcome* only: if the
  product's D3 selects "enable `HQ_OTA_HTTP` in the HA profile", that becomes
  a new platform task (product-plan revision), never a silent extension here.
  The platform-side owner of the open outcome is the product plan's D3
  (owner: project owner), scope: the HA profile's OTA trigger.
* Rejected P1 options are not implemented and are not tested: there is no
  "external transport owner" flag and no second transport mode. The
  composition that (b) would have supported is documented as rejected below.
* The rejected P3 alternatives (JSON/template light schemas, `switch` +
  `number` pair) stay recorded above; TASK-031/032 implement the default
  schema only.

## Scope narrowed by the approvals (TASK-029–TASK-035)

Only the tasks where an approval changes what is built or tested are listed;
every other task keeps its scope from the plan verbatim.

* **TASK-029 (will, P2 yes)** — unchanged.
* **TASK-030 (HA will, P2 yes)** — unchanged.
* **TASK-031 (light component, P3 yes)** — unchanged; the default-schema
  design with `HA_DISCOVERY_COMPONENT_LIGHT` and the raised
  `HA_DISCOVERY_PAYLOAD_MAX_BYTES`/`MQTT_APP_MESSAGE_MAX_LEN` bounds is the
  approved scope.
* **TASK-032 (platform light entity, P3 yes)** — unchanged.
* **TASK-033 (verified transport, P1 (a))** — narrowed. Under option (a) the
  adapter is the single owner of the verified snapshot, so the plan's
  requirement "a second `hq_integration_init()` after an external verified
  apply does not drop the TLS material" holds only in the form the approved
  design supports:
  * the adapter applies its own `mqtt_verified_config_t` through
    `mqtt_config_apply_verified()`; a second init that carries the same
    `/cert` paths re-applies the same CA/cert/key, so the material and the
    verified snapshot stay current — that case is tested;
  * an external apply whose address/client id/TLS material *differs* from the
    adapter's config is replaced by the adapter's snapshot (option (b) is
    rejected), and the task documents that as a rejected composition instead
    of promising preservation;
  * the plan's "(or introduce the approved P1 mechanism)" wording resolves
    to the three `hq_integration_config_t` fields; no additional mechanism is
    approved.
* **TASK-034 (mTLS broker test)** — narrowed: the mTLS case proves the
  adapter-owned composition of TASK-033. There is no "external owner"
  negative case (nothing to test: the mode does not exist).
* **TASK-035 (closeout)** — unchanged, plus one addition: the closeout must
  state that P1 (b)/(c) are rejected, that P4 stays deferred with the product
  D3 as owner, and must not claim a supported external-transport-owner mode.

### Product-plan impact — reported, not applied

The approvals have two consequences that are **outside this repository** and
therefore were *reported to the user* by TASK-028 instead of being written
into `/home/dima/projects/hq_workspace/tasks/hq_led_lamp-tasks.md`:

1. **Product D2 default vs. P3.** The product plan's D2 ("brightness
   coverage") defaults to (a) — *the product publishes its own discovery
   documents for a dimmable light* — precisely because the platform entity set
   was on/off only. With P3 approved, the platform provides that entity, so
   the product's option (c) ("extend the platform entity set") is what
   actually happens, and option (a) would now duplicate the platform's
   discovery documents. The product plan's D2 default and the TASK-502+
   scope notes assume (a); updating them is a product-plan edit the user must
   make (or delegate), not a silent change from here.
2. **Product D4 / the adapter as single transport owner (P1 (a)).** D4 files
   the missing LWT, which P2 now closes; D4's "platform follow-up task" is
   satisfied by TASK-030 and needs no product-side action beyond re-pinning.
   In addition, under P1 (a) the product must **stop relying on its own
   `mqtt_cfg` verified apply being preserved across `hq_integration_init()`**:
   after the re-pin, the HA profile passes the `/cert` paths through
   `hq_integration_config_t` and lets the adapter own the snapshot (the
   `mqtt_cfg` apply stays valid for the ThingsBoard profile only). Any product
   task that asserts the old composition needs a plan update — reported, not
   applied here.

Neither item changes the platform plan: TASK-029–TASK-035 are executed as
narrowed above, and the product plan is updated by its own task (TASK-501).

## Design deltas relative to the plan text

Three points where the audit found the plan's wording incomplete; each is
resolved above and needs no product-plan change:

1. **G1 is a verification gap, not only a "material dropped" gap.** The TLS
   files survive; the verified snapshot, the gate and the "verified server
   URL" answer do not. The P1 fix addresses both by making the adapter the
   owner of the verified apply.
2. **The 512-byte discovery budget must rise.** The plan says "raise the
   documented bound only if a test proves the minimal light document does not
   fit". Measured: the leanest dimmable light document is 560 B for `lamp01`,
   and 1136 B for the contract-maximum ids with every key. The bound therefore
   rises to 1536 B — above the 1136 B worst case with margin — and
   `MQTT_APP_MESSAGE_MAX_LEN` rises with it (TASK-031); the arithmetic and the
   memory cost of the larger command queue entry are in that task's scope. The
   measurement is recorded above and becomes a test assertion, satisfying the
   plan's condition.
3. **The will cannot be verified through the vendored broker's CONNECT
   parser.** `struct mg_mqtt_message` exposes no will fields, so the host
   test asserts on the CONNECT payload (or a raw socket) and the end-to-end
   assertion is the retained availability message after an unclean kill
   (TASK-029/034). The plan's "not sent on a clean disconnect" is asserted
   through the DISCONNECT path instead.

## Test inventory (what each task must extend)

### `tests/hq_homeassistant` — 22 + 17 Unity cases today

| Suite | Now | Extend in |
| --- | --- | --- |
| `ha_discovery_test.c` (17 cases, `hq_homeassistant_discovery_tests`, every profile) | component names, topics, switch/sensor/binary_sensor payloads, bounds, escaping, `test_payload_fits_the_transport_limit` | TASK-031: `HA_DISCOVERY_COMPONENT_LIGHT` name/topic; exact light payload reference document (all keys above); brightness-pair validation (half-specified → `INVALID_ARGUMENT`); `on_command_type`/`brightness_scale` validation and default omission; unchanged switch/sensor references; raised payload bound + worst-case size |
| `ha_integration_test.c` (22 cases at audit → 42 today: 25 after TASK-030, 35 after TASK-032, `hq_homeassistant_tests`, `CONFIG_HQ_HOMEASSISTANT` + the `mqtt_app_mock` double) | init validation, discovery set (the switch document of line 183: `homeassistant/switch/lamp01/light/config`), availability, state topic, command flow, deinit | TASK-030 (done): will registered with the exact availability topic/payload/qos/retain, will cleared on deinit, clean disconnect still publishes `offline` itself. TASK-032 (done): discovery topic is `homeassistant/light/lamp01/light/config` (and nothing on the old `switch` domain), the light document carries `state_value_template`, `brightness_state_topic`, `brightness_value_template`, `brightness_command_topic`, `brightness_command_template` and `brightness_scale` = `HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX`, every entity carries the shared state/availability topics without repeating Home Assistant's defaults, all documents fit the transport bound, `set_light` (`ON` / `OFF` from Home Assistant and the `{"on":…}` object) and `set_brightness` (`{"brightness":N}`) reach one handler over one subscription and answer on `.../cmd/<name>/res`, the bounds 0 and 100 are accepted and 101 / -1 / 65535 are rejected with the reason, a non-numeric brightness is rejected, and no rejected command changes the lamp. TASK-033 (done): `mqtts://` init with CA (+ optional client cert/key) goes through the verified apply (request values, SSL on, skip-verify off, CA/cert/key sources, registered gate); `mqtts://` without CA rejected; TLS material on `mqtt://` rejected; a half-specified client identity rejected; a second init after an external verified apply re-applies the same material (the mock records the second `mqtt_config_apply_verified()` call); a plaintext init never touches the verified apply — option (b)/(c) rejected in TASK-028, so no "external owner" case (see below) |

Test double gap: `tests/thingsboard/mqtt_app_mock.c` implements the
`mqtt_app.h`/`mqtt_config.h` surface manually (no `mqtt_config_apply_verified`,
no `mqtt_app_set_config_validation_callback` recording beyond a stub at line
299, no `mqtt_app_set_will`). TASK-029/030/033 must extend the mock with:
`mqtt_app_set_will()` (record topic/payload/qos/retain, reset in
`mqtt_app_mock_reset()`), `mqtt_config_apply_verified()` (record the
`mqtt_verified_config_t` and its status), and an accessor for the registered
validation callback. `tests/hq_homeassistant` CMake registration lives in
`tests/CMakeLists.txt` (discovery: lines 1344–1370; integration: 1378–1421).

**All three extensions are done** (TASK-029/030/033): the double records the
will, records the verified apply (`mock_verified`: last request, apply count,
status) and exposes the registered validation callback as
`mock_config_validator`. The double's `mqtt_config` stand-in is compiled out by
`MQTT_APP_MOCK_REAL_CONFIG`, which the TASK-033 suite
(`hq_homeassistant_verified_transport_tests`, 8 cases, `tests/CMakeLists.txt`)
defines so the **real** `mqtt_config.c` codec is linked instead: that suite
asserts the verified configuration (`SSL` on, skip-verify off, CA/cert/key
sources with their resolved PEM), `mqtt_config_verified_is_current()` and the
registered gate against the codec that will actually run on the device,
generating its certificates into the mounted test filesystem.

### `tests/mqtt` — 6 + 4 + 1 Unity cases today

| Suite | Now | Extend in |
| --- | --- | --- |
| `mqtt_config_test.c` (`mqtt_tests`, 6 cases) | defaults, save callback, cert sources, roundtrip | TASK-033 only if the contract change touches `mqtt_config` (it does not: the will is not a config value, and `apply_verified` is unchanged) — expected: no change |
| `mqtt_safety_gate_test.c` (`mqtt_safety_tests`, 4 registered cases, in-process mongoose broker; the two extra `test_fs_setup`/`test_fs_teardown` functions are the filesystem helpers, lines 260/279) | observer fan-out, rejected apply-config does not reconnect, gate blocks unverified mutations, fail-closed without validator | TASK-029: will is registered on connect (inspect the CONNECT packet the in-process broker receives — the vendored `mg_mqtt_message` does not expose will fields, so the assertion parses the CONNECT payload or uses a raw socket), no will when unset, no will on a clean `mqtt_app_deinit()` |
| `mqtt_functional_test.c` (`mqtt_functional_tests`, 1 case, TLS broker on 127.0.0.1:8883) | connect/sub/pub/unsub/reconfigure against a real broker | TASK-029/030: a will case over the TLS broker (unclean close → broker publishes the will); keep the single-case count or update the harness expectation |

`tests/mqtt` has no CMakeLists of its own: the suites are registered in
`tests/CMakeLists.txt` (lines 402–474) and gated by `CONFIG_HQ_MQTT` /
`CONFIG_HQ_MONGOOSE`.

### `tests/config_negative` — 9 forbidden configurations today

Every `*.defconfig` must fail configuration with its `# expect:` tokens
(`scripts/check_profiles.sh` negative group; `scripts/validate_config.py`).
This plan adds **no Kconfig choice** (the will and the TLS fields are API,
not configuration), so the existing nine stay as they are. TASK-035 re-runs
the group and only adds a defconfig if a new symbol appears — the only
candidate is the raised `MQTT_APP_MESSAGE_MAX_LEN` buffer bound if it is
expressed as a Kconfig symbol with constraints.

### Broker integration harness — `scripts/validate_broker_integration_tests.sh`

Today: `mqtt_functional_tests` (TLS broker 8883, 1 case),
`tb_reconnect_integration_tests` (Mosquitto 1884, 2 cases),
`tb_tls_integration_tests` (TLS endpoints 8885/8886, 3 cases), plus the
setup-failure case; 26 assertions, all green on this tree. Certificates come
from `scripts/generate_mqtt_test_certs.sh` (`/cert/`, gitignored) and the
TLS harnesses create their own material under `cert/tls_it/` (gitignored).

* TASK-029/030 (done): the harness gained the will observation (kill the client
  uncleanly, read the retained availability payload from the broker). A new
  binary means a new `validate_unity_result "…" "$BIN" "$rc" "$log" N`
  call and a `skip` branch when Docker/certificates are missing.
* TASK-032 (done): `hq_homeassistant_broker_tests` (new target in
  `tests/CMakeLists.txt`, plaintext Mosquitto on `127.0.0.1:1889`,
  `HQ_HA_LIGHT_BROKER_URL`) asserts the dimmable light on the wire: the
  discovery documents of all three entities, the `light` document's templates
  and command topics, the on/off and brightness command flow with the answers on
  `.../cmd/<name>/res` (the raw `ON`/`OFF` payload arrives as
  `{"payload":"ON"}`; brightness as `{"brightness":N}`), the applied
  state document Home Assistant reads, and the rejection of an out-of-bounds
  brightness without a state change. Three Unity cases, `77` without a broker.
* TASK-034: a new HA mTLS case — local TLS broker from
  `generate_mqtt_test_certs.sh`, the `hq_homeassistant` adapter connecting
  through the TASK-033 path, discovery/state/availability asserted on the
  wire, the TASK-030 will observed on an unclean kill, plus the negative
  cases (unknown CA, hostname mismatch, plaintext to a TLS port). The
  adapter binary needs its own target (the existing
  `hq_homeassistant_tests` uses the double, not a real broker) and a Unity
  case count in the harness.

Both scripts must keep the "never pass silently" rule: a run without broker or
certificates is reported as NOT RUN (today's harness wording) and never counted
as passing. The plan's precondition names exit `77` with a clear message for
tests that need a broker/certificates; the new HA cases adopt that exit code,
the existing harness keeps its NOT RUN accounting until TASK-034 unifies them.

### `examples/smart_home_ha` and its smoke test

`examples/smart_home_ha/smart_home_ha.c` publishes
`{"light":{"on":…},"uptime_ms":…,"state":…,"reason":…}` (lines 219–240),
parses `set_light` (`parse_light_command()`, lines 258–289) and answers on
`.../cmd/set_light/res`. `smart_home_ha_smoke_test.py` (registered as
`smart_home_ha_smoke_test` in `examples/smart_home_ha/CMakeLists.txt:57–69`,
label `unit`) runs the binary with no broker and asserts the lifecycle.

* TASK-032 (done): the example gained `light.brightness` (state publication,
  `set_brightness` handler with the documented `0..100` bounds and an explicit
  rejection instead of clamping, `set_light` restoring the default brightness
  when the lamp was at 0), its README's state document, discovery topic list and
  command table were updated, and the smoke test keeps asserting "no state
  before ONLINE" (it does not parse the state document, so no new assertion was
  needed — the brightness behaviour is covered by the two HA suites).
* TASK-035: the example README and the platform `README.md` documentation
  list describe the final contracts; the example must still build in POSIX
  (`defconfig/smart_home_ha.defconfig`) and in the ESP-IDF example project
  (`examples/smart_home_ha/esp`, `defconfig/smart_home_ha_esp.defconfig`).

### Not affected

`tests/thingsboard/*` (the ThingsBoard integration and its mock consumers),
`tests/config_negative/*` (no new symbol today),
`src/integrations/hq_thingsboard/*` (TASK-033 states it explicitly), and
`tools/layers.yml` (no new component or file: the changes stay inside
`hq_mqtt`, `hq_homeassistant` and the header-only `hq_integration`).

## Consequences

* TASK-028 approved P1 (a), P2 yes, P3 yes, P4 defer (see "Decision record
  (TASK-028)"); TASK-029 onward is unblocked. Only P4's outcome stays open,
  owned by the product decision D3, and it blocks nothing in this plan.
* `hq_integration.h` grows three optional fields and gains a documented
  verified-TLS contract; every existing consumer (examples, `hq_cmd`, the
  platform tests) compiles unchanged because the fields are optional and
  `mqtt://` behaviour is bit-identical.
* `hq_led_lamp` re-pins its submodule gitlink after TASK-035 and passes
  `ca_path`/`client_cert_path`/`client_key_path` from the `/cert` paths
  `mqtt_cfg` already resolves, instead of relying on an external verified
  apply that the adapter owns (P1 (a); see "Product-plan impact").
* Two buffer bounds move (`HA_DISCOVERY_PAYLOAD_MAX_BYTES`,
  `MQTT_APP_MESSAGE_MAX_LEN`) because a dimmable default-schema light
  document (560 B leanest, 1136 B contract-maximum, for `lamp01`) does not
  fit 512 B; the measured sizes are in this record and are pinned by a test.
* No source change in TASK-027/TASK-028: `bash scripts/posix_build.sh` and
  `bash scripts/check_profiles.sh` pass on both commits and prove it.

## Validation evidence of the audit commit

Run on this tree (audit-only commit, no source change):

| Check | Result |
| --- | --- |
| `bash scripts/posix_build.sh` | PASS (exit 0) |
| `bash scripts/check_profiles.sh` | PASS: 18 passed, 0 failed, 6 skipped (the six ESP profiles: `IDF_PATH` is not set — recorded as *not run*) |
| `python tools/check_deps.py --strict` (run by `check_profiles.sh`) | PASS: no cycles, no undeclared includes, no layer violations |
| `ctest --test-dir build -L unit --output-on-failure` | PASS: 42 tests registered under the `unit` label, 0 failures (60 s wall time) |
| `bash scripts/validate_broker_integration_tests.sh build` | PASS: 26 passed, 0 failed, 0 not-run (mqtt_functional 1 case, tb_reconnect 2 cases, tb_tls 3 cases, plus the setup-failure case) |
| `bash scripts/esp_build.sh` | NOT RUN: no ESP-IDF/toolchain result available in this environment (`IDF_PATH` unset; the six ESP profiles were skipped by `check_profiles.sh` for the same reason) |

Both commands were also re-run after this document was added, with the same
results, confirming the ADR is documentation-only.

## Validation evidence of the decision commit (TASK-028)

Run on this tree after the decision record was written (documentation-only
change; re-verified so the record never claims an unrun check):

| Check | Result |
| --- | --- |
| `cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON` + `cmake --build build` | PASS (exit 0) |
| `ctest --test-dir build -L unit --output-on-failure` | PASS: 42 tests, 0 failures (60 s) |
| `bash scripts/check_profiles.sh` (without `IDF_PATH`) | PASS: 18 passed, 0 failed, 6 skipped (six ESP profiles — `IDF_PATH` unset, recorded as *not run*) |
| `python tools/check_deps.py --strict` | PASS: no cycles, no undeclared includes, no layer violations |
| `bash scripts/validate_broker_integration_tests.sh build` | PASS: 26 passed, 0 failed, 0 not-run |
| `bash scripts/esp_build.sh` equivalent — `source /home/dima/projects/esp-idf/export.sh`, `examples/esp/wifi_provisioning_demo`, `rm -f sdkconfig`, `idf.py fullclean`, `idf.py build` | **RUN, PASS**: `Project build complete`, no `error:`, 1 pre-existing warning |
| `bash scripts/check_profiles.sh` *with* `IDF_PATH` exported | **FAIL on an environment prerequisite, not on the tree**: with `IDF_PATH` set the script selects the ESP-IDF venv interpreter (`~/.espressif/python_env/idf5.5_py3.12_env/bin/python3`) for the POSIX profile configure too, and that venv cannot `import jsonschema`, so `cmake/codegen.cmake:70` aborts every POSIX configure (16 passed, 7 failed; the three ESP profiles still configure). The same script passes 18/0/6 without `IDF_PATH` and the ESP binaries build with `IDF_PATH` set, so this is a local toolchain gap (`pip install pyyaml jsonschema` into the IDF venv), not a repository regression — the commit changes only Markdown. |
| `pytest tests/tools` (the `tools_tests` suite) | PASS: 130 passed |

The TASK-027 row above records `bash scripts/esp_build.sh` as *not run* for
that commit; it was run here and passes, so no ESP check remains unrun for the
audit or the decision record.

## Task record (TASK-027)

| Item | Value |
| --- | --- |
| HEAD before | `b8cee80` (clean worktree, only `docs/adr/` added by this task) |
| HEAD after | this commit — documentation only (`docs/adr/`), no source, test, header, Kconfig or defconfig change |
| Files added | `docs/adr/README.md` (index and conventions), `docs/adr/0002-ha-product-enablement.md` (this record) |
| Files touched | `README.md` documentation index only (one bullet linking `docs/adr/`) |
| Source files changed | none — no file under `src/`, `tests/`, `examples/`, `defconfig/`, `cmake/`, `tools/` or any Kconfig |
| Next task | TASK-028 collects the P1–P4 approvals into this record and unblocks TASK-029 |

## Task record (TASK-028)

| Item | Value |
| --- | --- |
| HEAD before | `a9d8615` (TASK-027 audit commit, clean worktree) |
| HEAD after | this commit — documentation only (`docs/adr/`), no source, test, header, Kconfig or defconfig change |
| Files touched | `docs/adr/0002-ha-product-enablement.md` (Status, P1–P4 headings, "Decision record", "Scope narrowed by the approvals", "Validation evidence of the decision commit", this record) and `docs/adr/README.md` (status column only) |
| Decisions recorded | P1 (a) approved, P2 do-it approved, P3 do-it-in-the-platform approved, P4 defer approved (outcome open, owner product D3) |
| Scope notes adjusted | TASK-033 and TASK-034 narrowed (the external-transport-owner composition is rejected; the second-init case is tested only for the adapter's own re-apply), TASK-035 gains one closeout statement; TASK-029–TASK-032 unchanged |
| Product-plan impact | two items reported to the user (product D2 default vs. P3, product D4 + `mqtt_cfg`/single-owner under P1 (a)); `tasks/hq_led_lamp-tasks.md` was **not** modified |
| Blocks | none for TASK-029 onward; the open P4 outcome blocks nothing in this plan |
| Next task | TASK-029 (broker last will, P2) — first implementation task, unblocked by the P2 approval |

## Task record (TASK-032)

| Item | Value |
| --- | --- |
| HEAD before | `9fe61ad` (TASK-031 commit, clean worktree) |
| HEAD after | this commit |
| Files touched | `src/integrations/hq_homeassistant/ha_integration.c` (entity set), `src/integrations/hq_integration/include/hq_integration.h` (state-document contract, `HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX`), `src/integrations/hq_homeassistant/README.md`, `examples/smart_home_ha/{smart_home_ha.c,README.md}`, `tests/hq_homeassistant/{ha_integration_test.c,ha_broker_test.c}` (new), `tests/CMakeLists.txt` (new target), `scripts/validate_broker_integration_tests.sh` (new case), this record |
| Entity set | `s_entities[]` describes `light` as `HA_DISCOVERY_COMPONENT_LIGHT` (the `switch` description is gone) with `state_value_template` reading `light.on`, `brightness_value_template` reading `light.brightness`, `command` = `set_light`, `brightness_command` = `set_brightness`, `brightness_command_template` = `{"brightness": {{ value }}}` and `brightness_scale` = `HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX` (100). `on_command_type` stays at Home Assistant's default `last`. The uptime sensor and the online binary sensor are byte-identical to TASK-026. |
| Command dispatch | Unchanged in shape: `normalize_payload()` already delivers any `cmd/<name>` payload as a JSON object (`ON`/`OFF` arrive as `{"payload":"ON"}`/`{"payload":"OFF"}`, `{"brightness":42}` unchanged) and `ha_integration_on_message()` already publishes the handler's answer on `.../cmd/<name>/res`. The adapter adds no brightness policy: the range belongs to the application, which answers `REJECTED` with the reason and publishes the state it applied. |
| Contract | `hq_integration.h` gained a "The platform state document" section (the members of the platform state document, the two light commands and their effect on it) plus the `HQ_INTEGRATION_LIGHT_BRIGHTNESS_MAX` bound; the file header and `hq_integration_publish_state()` point at it. No other integration changed: ThingsBoard ignores the entity set and Node-RED publishes the document as-is. |
| Example | `smart_home_ha` publishes `light.on` and `light.brightness`, handles `set_brightness` with the documented bounds (a value outside `0..100` is rejected, never clamped; 0 = off, `>0` = on) and `set_light` restoring the default brightness when the lamp was at 0; its README documents the new discovery topic, the state document and the command table. |
| Tests | `ha_integration_test.c` 25 -> 35 cases (discovery of all entities, the light document's templates/topics/scale, the shared keys per entity, the transport bound, `set_light` and `set_brightness` flows with results, the bounds and the rejection cases, one subscription). New `hq_homeassistant_broker_tests` (3 cases) asserts the same flow on the wire against the harness broker on `127.0.0.1:1889`, exit `77` without one. |
| Validation | POSIX `ctest -L unit`: `posix.defconfig` 42/42 and `smart_home_ha.defconfig` 40/40 (the profile that enables `CONFIG_HQ_HOMEASSISTANT`, so the HA adapter and broker suites are in it), zero compiler warnings. Broker harness 47 passed / 0 failed / 0 not-run (6 binaries, `hq_homeassistant_broker_tests` included), stable over three consecutive runs of the new suite. `bash scripts/check_profiles.sh` in the plain shell: 18 passed / 0 failed / 6 skipped (the 6 skips are the ESP profiles, `IDF_PATH` unset). `python tools/check_deps.py --strict` clean (26 edges, no violations). ESP builds **run** with ESP-IDF v5.5.5 (`idf.py fullclean && idf.py build`): `examples/esp/wifi_provisioning_demo` and `examples/smart_home_ha/esp`, both exit 0; the only warning is the pre-existing `captive_dns_server.c:34 be16 defined but not used`, so no new warning. `smart_home_ha` built in POSIX from `defconfig/smart_home_ha.defconfig` and its `smart_home_ha_smoke_test` passes. `scripts/format.sh --check` reports only the three pre-existing `hq_net` files (untouched here). The example was also driven against a live Mosquitto: `set_brightness` 77 applied and answered on `.../cmd/set_brightness/res`, 500 rejected with `{"error":"brightness out of range","min":0,"max":100}` and no state change, `set_light` `ON`/`OFF` answered on `.../cmd/set_light/res`, and the routine state publication carried `{"light":{"on":…,"brightness":…},…}`. |
| Environment note | `check_profiles.sh` never both builds the ESP profiles and passes the POSIX ones in this environment: after `source $IDF_PATH/export.sh` the ESP-IDF virtualenv python is first on `PATH`, and `cmake/codegen.cmake:70` then refuses it for lacking `jsonschema`, so all six POSIX profiles fail at configure. The same failure reproduces on an unmodified `9fe61ad` worktree under the same shell (`git worktree add`, submodule symlinks, identical `cmake/codegen.cmake:70` error), so it is environmental and not a regression of this commit; the ESP profiles pass in that shell. The two runs are therefore reported separately, never mixed into one "18 passed" claim. |
| Next task | TASK-033 (verified-transport composition, P1 (a)) |

## Task record (TASK-033)

| Item | Value |
| --- | --- |
| HEAD before | `d500eee` (TASK-032 commit, clean worktree) |
| HEAD after | this commit |
| Files touched | `src/integrations/hq_integration/include/hq_integration.h` (three TLS fields, `HQ_INTEGRATION_CERT_PATH_MAX_LEN`, "Verified TLS transport" contract), `src/integrations/hq_homeassistant/ha_integration.c` (`configure_transport()`, the endpoint/TLS matrix, the verified apply, snapshot release on deinit), `examples/smart_home_ha/smart_home_ha.c` (+ its README), `tests/hq_homeassistant/{ha_integration_test.c,ha_verified_transport_test.c}` (new suite), `tests/thingsboard/mqtt_app_mock.{c,h}` (verified-apply records, `MQTT_APP_MOCK_REAL_CONFIG`), `tests/CMakeLists.txt` (new target), this record |
| Contract | `hq_integration_config_t` gained `ca_path`, `client_cert_path` and `client_key_path` (caller-owned, bounded by the new `HQ_INTEGRATION_CERT_PATH_MAX_LEN`, copied during init like every other field). No `skip_verify`-like field exists: the contract can only *raise* the session to a verified one. A new "Verified TLS transport" section states the rules (`mqtts://` requires a CA; a half-specified client identity, or any TLS material on `mqtt://`, is `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`; a missing/unreadable certificate is a configuration error; the integration is the single owner of the snapshot and the rejected "external transport owner" composition is named as such). |
| Adapter | The raw `mqtt_config_init()` + setter block in `hq_integration_init()` is gone. `configure_transport()` keeps the setter sequence for `mqtt://` (preceded by `mqtt_config_invalidate_verified()` so a plaintext session can neither inherit nor leave a fail-closed gate) and calls `mqtt_config_apply_verified()` for `mqtts://`, which turns TLS on, clears skip-verify, resolves CA/cert/key and registers the configuration-owner gate for every later reconnect. `MQTT_VERIFIED_CONFIG_APPLY_ERROR` maps to `HQ_INTEGRATION_ERR_TRANSPORT`, every other rejection to `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`, and both abort init after `reset_state()`. `hq_integration_deinit()` releases the snapshot it applied. |
| Behavior preserved | `mqtt://` sessions keep address/client id/user name/password/SSL=false byte-for-byte (no verified apply, no gate); a consumer that passes no TLS material is unchanged; keepalive, discovery, availability (will), command flow, state topic and status are untouched; `hq_thingsboard` is not modified. |
| Tests | `ha_integration_test.c` 35 -> 42 cases (the `mqtts://`-without-CA rejection, TLS material on a plaintext endpoint, the half-specified identity, the verified apply with CA + client cert/key, server-only TLS, a second init after an external verified apply, and "a plaintext init does not touch the verified apply"). New `hq_homeassistant_verified_transport_tests` (8 cases) links the **real** `mqtt_config` codec (the double is compiled with `MQTT_APP_MOCK_REAL_CONFIG`, so exactly one definition is linked) and asserts SSL on, skip-verify off, the CA/cert/key sources and their resolved PEM, `mqtt_config_verified_is_current()` and the registered gate; certificates are generated into the mounted test filesystem. The `mqtt_app_mock` double gained `mqtt_config_apply_verified()` (request record + status), the registered-validation-callback observation and the gate stand-in. |
| Validation | POSIX `ctest -L unit`: `posix.defconfig` 42/42 and `smart_home_ha.defconfig` 41/41, zero compiler warnings; `hq_homeassistant_tests` 42 cases and `hq_homeassistant_verified_transport_tests` 8 cases, both green. Broker harness 47 passed / 0 failed / 0 not-run. `bash scripts/check_profiles.sh`: 18 passed / 0 failed / 6 skipped (six ESP profiles, `IDF_PATH` unset). `bash scripts/posix_build.sh`: exit 0. `python tools/check_deps.py --strict`: clean. `scripts/format.sh --check`: only the three pre-existing `hq_net` files. ESP build **run** with ESP-IDF v5.5.5 (`examples/esp/wifi_provisioning_demo`, `idf.py fullclean && idf.py build`, exit 0) with only the pre-existing `captive_dns_server.c:34 be16 defined but not used` warning. |
| Next task | TASK-034 (mTLS broker test) |

## Task record (TASK-034)

| Item | Value |
| --- | --- |
| HEAD before | `1d0df98` (TASK-033 commit, clean worktree) |
| HEAD after | this commit |
| Files touched | `tests/hq_homeassistant/ha_mtls_broker_test.c` (new suite), `tests/CMakeLists.txt` (new target `hq_homeassistant_mtls_broker_tests`), `scripts/validate_broker_integration_tests.sh` (new section 1e: two TLS Mosquitto endpoints on `127.0.0.1:8890/8891`, the negative-certificate set generated under the gitignored `build/ha_mtls_certs/`), this record |
| What the case proves | The `hq_homeassistant` adapter opens a **verified mTLS session** through the TASK-033 path (`mqtts://` + CA + client certificate/key, applied by the adapter itself via `mqtt_config_apply_verified()`) against a real broker whose TLS listener has `require_certificate true`. Five Unity cases: (1) the discovery documents of the platform entity set (the dimmable `light` of TASK-031/032 with its brightness pair, the uptime sensor, the online binary sensor), the state document and the `online` availability birth arrive on the wire, and a clean shutdown publishes `offline` itself with no broker will on top; (2) the TASK-030 availability will: a SIGKILL of the device process (no MQTT DISCONNECT) makes the broker publish `offline`, retained, on the availability topic; (3) a client identity signed by an unknown CA is rejected by the broker; (4) a trusted client that connects to the hostname-mismatch endpoint (a `wronghost.local` certificate) is rejected by the client's own hostname/CA verification; (5) a plaintext MQTT CONNECT against the TLS port is answered by a TLS alert/close, never a CONNACK. TLS verification is never bypassed anywhere: the suite never sets a skip-verification flag, the observer connects with the harness CA as trust anchor plus the client identity and hostname check, and the adapter path is the verified apply. |
| Harness contract | `scripts/validate_broker_integration_tests.sh` (section 1e) starts two `eclipse-mosquitto:2` containers: `127.0.0.1:8890` (trusted, serving `cert/server.crt` from `bash scripts/generate_mqtt_test_certs.sh`, SAN `DNS:localhost,IP:127.0.0.1`, demanding the generated client identity) and `127.0.0.1:8891` (hostname mismatch: a `wronghost.local` certificate issued by a second CA). The negative client material (a second CA and the client identity it signed) is generated with `openssl` into the gitignored `build/ha_mtls_certs/` directory — deliberately *not* under `cert/tls_it/`, whose flat contents the ThingsBoard TLS harness owns and whose `rm -f "$CERT_DIR"/*` cleanup a subdirectory would break. All paths are handed to the binary through `HQ_HA_MTLS_{BROKER_URL,MISMATCH_URL,CA_PATH,CLIENT_CERT_PATH,CLIENT_KEY_PATH,UNKNOWN_CA_PATH,UNTRUSTED_CERT_PATH,UNTRUSTED_KEY_PATH}`; the binary provisions the bytes into its own mounted test filesystem and never logs them. With no broker or no certificate set the binary prints the reason and exits `77`, which the harness reports as NOT RUN and never counts as a pass. |
| Exact run command | `bash scripts/generate_mqtt_test_certs.sh && bash scripts/validate_broker_integration_tests.sh build` (the harness configures and builds `$PWD/build` itself, then runs all seven broker binaries including the new one; the mTLS section is `==> hq_homeassistant_mtls_broker_tests — mTLS brokers on 127.0.0.1:8890 / 8891`). The binary alone: `HQ_HA_MTLS_BROKER_URL=mqtts://127.0.0.1:8890 HQ_HA_MTLS_MISMATCH_URL=mqtts://127.0.0.1:8891 HQ_HA_MTLS_CA_PATH=cert/ca.crt HQ_HA_MTLS_CLIENT_CERT_PATH=cert/client.crt HQ_HA_MTLS_CLIENT_KEY_PATH=cert/client.key HQ_HA_MTLS_UNKNOWN_CA_PATH=build/ha_mtls_certs/ca_wrong.crt HQ_HA_MTLS_UNTRUSTED_CERT_PATH=build/ha_mtls_certs/client_untrusted.crt HQ_HA_MTLS_UNTRUSTED_KEY_PATH=build/ha_mtls_certs/client_untrusted.key build/tests/hq_homeassistant_mtls_broker_tests` (exit `0`, `5 Tests 0 Failures 0 Ignored`, verdict `OK`). |
| Validation | `bash scripts/validate_broker_integration_tests.sh build`: **54 passed, 0 failed, 0 not-run** (the mTLS section reports the 5 Unity cases of the new binary; the six pre-existing sections unchanged). Skip path verified: with the brokers stopped the binary prints `SKIP: no mTLS MQTT broker at …` and exits `77`, and the harness reports NOT RUN. `ctest --test-dir build -L unit`: 42/42 green. `bash scripts/posix_build.sh`: exit 0. `bash scripts/check_profiles.sh`: 18 passed / 0 failed / 6 skipped (six ESP profiles, `IDF_PATH` unset). `python tools/check_deps.py --strict`: clean (the suite is a test, no new source registration). ESP build **not run** for this commit: no component in an ESP profile changed (test + script only), so no IDF result is claimed. |
| Secrets | No certificate or key material is added by this commit: the test certificate set under `cert/` is the pre-existing tracked development fixture (commit `d022904`, SAN `DNS:localhost, IP:127.0.0.1`), and the newly generated harness material (the second CA and the identities it signed) lives only in the gitignored `build/ha_mtls_certs/` (`git check-ignore` confirms). `git status` after a full harness run shows no new untracked certificate. Nothing is printed: the suite logs endpoints and paths, never PEM bytes. |
| Next task | TASK-035 (closeout) |

## Closeout (TASK-035)

Final record of the plan. It states the revision the product pins, the checks
that were run and the ones that were not, the deferred P4 decision and the
re-pin instruction for `hq_led_lamp`.

### The revision the product pins

| Item | Value |
| --- | --- |
| Plan commits | `a9d8615` TASK-027 → `35436f6` TASK-028 → `2e552b2` TASK-029 → `224767f` TASK-030 → `9fe61ad` TASK-031 → `d500eee` TASK-032 → `1d0df98` TASK-033 → `094395f` TASK-034 → `4438042` TASK-035 → `1f9cdc7` TASK-035 documentation correction |
| HEAD before TASK-035 | `094395f` (`TASK-034: Add an mTLS broker integration test for the HA adapter`, clean worktree) |
| **Revision to pin** | **`1f9cdc7`** (`TASK-035: Pin the discovery payload sizes the documentation quotes`), the last commit of the plan |
| How to verify the pin | `git log -1 --format=%s 1f9cdc7` → the subject above; `git rev-parse 1f9cdc7^{commit}` resolves the same hash the product's gitlink records. The annotated tag **`ha-enablement-closeout`** names the closeout commit `4438042`, one commit *earlier*: do not pin the tag, pin `1f9cdc7` |
| Previous product pin | `0726ba9` (TASK-026), the revision the audit was performed against |

`4438042` was the original closeout commit, and a first follow-up (`4b0469a`)
recorded its hash in this record and in the README. Verifying that commit against
the tree found a documentation defect, which is why the pin moved one commit
further:

* the discovery payload bound was quoted with two different rounded figures —
  "about 1.1 KiB" in the `MQTT_APP_MESSAGE_MAX_LEN` Kconfig help and "about
  1.3 KiB" in `docs/KCONFIG_GUIDE.md` — and neither could be re-derived from the
  tree;
* the `HA_DISCOVERY_PAYLOAD_MAX_BYTES` comment quoted a 1287-byte measurement
  taken on a different device identity than the surrounding text describes;
* the claim that a description with every optional light key at
  contract-maximum identities still fits the 1536-byte bound was **wrong**
  (measured 1607 bytes).

`1f9cdc7` corrects all of them, states the measured sizes identically in the
three places and pins them with exact assertions in
`test_payload_fits_the_transport_limit()`, so the prose can no longer drift from
the builder. It is therefore the revision whose documentation describes the tree
it sits in, and the only one this record recommends. `4438042` and `4b0469a`
remain in the history; they are superseded for pinning purposes by `1f9cdc7`.

The plan's source code is identical between `4438042` and `1f9cdc7`: the later
commit changes no implementation, only the three documentation statements, the
test assertions that back them, and the recorded pin. A descendant is acceptable
only if it is reviewed as a platform change of its own (see the re-pin
instruction below); this record does not move to a later commit by itself.

Like `4438042`, `1f9cdc7` could not name its own hash, so the pin is recorded in
the documentation-only bookkeeping commit that follows it (the one that carries
this paragraph). That commit re-points this record and the README at `1f9cdc7`
and changes no code, test or configuration, so the pin stays `1f9cdc7`: pinning
the bookkeeping commit instead would only add a commit whose own text names a
different revision. Use `git rev-parse 1f9cdc7^{commit}` to resolve the pin, not
`git log -1` on the branch.

### Checks run / not run on the final commit

Every row below was executed on `1f9cdc7` and then on the documentation-only
bookkeeping commit that records this pin. That commit changes no build input —
sources, tests, Kconfig, defconfigs, `tools/layers.yml` and the workflows are
byte-identical to `1f9cdc7` — so the results apply to the pinned revision
unchanged. HIL and P4/OTA are *not* run and are recorded as such at the bottom of
the table; nothing here is claimed that was not executed.

| Check | Result |
| --- | --- |
| `cmake -B build -DHQ_DEFCONFIG=defconfig/posix.defconfig -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON` + `cmake --build build` | **run, pass** (exit 0, zero compiler warnings) |
| `ctest --test-dir build -L unit --output-on-failure` (`posix` profile) | **run, pass**: 42/42 tests, 0 failures |
| `ctest --test-dir build_profiles/smart_home_ha -L unit` (the Home Assistant profile) | **run, pass**: 41/41 tests, 0 failures, including `hq_homeassistant_discovery_tests` (23 cases), `hq_homeassistant_tests` (42 cases) and `hq_homeassistant_verified_transport_tests` (8 cases) |
| `bash scripts/validate_broker_integration_tests.sh build` | **run, pass**: 54 passed / 0 failed / 0 not-run — the seven broker binaries (`mqtt_functional_tests` 1, `mqtt_will_broker_tests` 2, `hq_homeassistant_will_broker_tests` 2, `hq_homeassistant_broker_tests` 3, `hq_homeassistant_mtls_broker_tests` 5, `tb_reconnect_integration_tests` 2, `tb_tls_integration_tests` 3) plus the setup-failure case |
| `python tools/check_deps.py --strict` | **run, pass**: 26 edges, 0 cycles, 0 undeclared includes, 0 layer violations (`tools/layers.yml` unchanged by this plan — no new component or source registration was needed) |
| `bash scripts/posix_build.sh` | **run, pass** (exit 0) |
| `bash scripts/check_profiles.sh` **without** `IDF_PATH` | **run, pass**: 20 passed / 0 failed / 6 skipped (the five ESP profiles and the ESP `core_cli` project, `IDF_PATH` unset — recorded as *not run*, never as a pass). 20 because the two new negative configurations are now part of the gate |
| `bash scripts/check_profiles.sh` **with** `IDF_PATH` (ESP-IDF v5.5.5) | **run, pass**: 26 passed / 0 failed / 0 skipped — the five ESP profiles, the ESP `core_cli` project and the same POSIX/negative checks in one shell (see the environment note below) |
| `bash scripts/esp_build.sh` equivalent — `source $IDF_PATH/export.sh`, `examples/esp/wifi_provisioning_demo`, `rm -f sdkconfig`, `idf.py fullclean && idf.py build` | **run, pass** (exit 0); the only warning is the pre-existing `captive_dns_server.c:34: 'be16' defined but not used` |
| `pytest tests/tools -q` | **run, pass**: 132 passed (the 130 of TASK-026 plus the two parameterized cases of the two new negative configurations, which the suite picks up automatically) |
| `scripts/format.sh --check` | **run**: only the three pre-existing `hq_net` files (`hq_net.c`, `backends/wifi/hq_net_backend_wifi.c`, `backends/eth/hq_net_backend_eth.c`) report violations — none is touched by this plan, and every file this plan changed is clang-format clean |
| HIL / on-device validation | **not run**: no board is attached in this environment. The on-device half of the Home Assistant migration is the product's HIL stages (product TASK-512–TASK-515), not a platform check |
| OTA under the HA profile (P4) | **not implemented, by decision**: see "P4 — OTA for the HA profile" and the deferred-decision note below |

### Environment note (the two shell modes of the profile gate)

`scripts/check_profiles.sh` builds the POSIX profiles with the host toolchain and
the ESP profiles with ESP-IDF. The two halves have a tooling prerequisite that
differed between shells until this closeout:

* **without `IDF_PATH`** the gate builds the POSIX profiles, the core-only tests,
  the `core_cli` POSIX binary and every negative configuration, and reports the
  five ESP profiles and the ESP `core_cli` project as skipped. Result on this
  commit: **20 passed / 0 failed / 6 skipped** (20 = the 18 of TASK-026 plus
  the two negative configurations added here). This is the mode a CI runner
  without ESP-IDF uses.
* **with `IDF_PATH`** `export.sh` puts the ESP-IDF virtualenv first on `PATH`,
  and the vendored mbedtls generator (`third_party/mbedtls/tf-psa-crypto`, needs
  `jsonschema` and `jinja2`) and `cmake/codegen.cmake` (needs `jsonschema`) then
  run under that interpreter. On the pre-closeout tree that venv had neither
  module, so the POSIX profiles failed at generate time in mbedtls while the ESP
  profiles passed — an environment prerequisite, not a tree regression (the same
  failure reproduces on an unmodified `9fe61ad` worktree). Installing the two
  modules into the venv
  (`python3 -m pip install jsonschema jinja2` after `source $IDF_PATH/export.sh`;
  a machine-local tooling step, no repository change) removes the split, and the
  gate then passes **26 passed / 0 failed / 0 skipped** in a single shell with
  both halves.

Both numbers are reported because both were measured: `20/0/6` for the ESP-less
shell, `26/0/0` for the complete run. No check is claimed that was not executed.

### Deferred decision (P4, OTA under the HA profile)

P4 stays **deferred**, exactly as approved in TASK-028, and this plan implements
none of it:

* the HA profile has **no OTA trigger**: `tb_ota_manager` needs a ThingsBoard
  session and is absent from `HQ_INTEGRATION_HOMEASSISTANT`; the platform
  transport `hq_ota_http` is compiled into the profile (`CONFIG_HQ_OTA_HTTP`)
  but has no caller outside its own tests;
* the *outcome* is owned by the product decision **D3** ("OTA under the HA
  profile", options (a) enable `HQ_OTA_HTTP`, (b) serial/`idf.py flash` only,
  (c) defer). D3 was still open at TASK-028 and is still open here; if it
  selects (a), that becomes a **new platform task in a product-plan revision**,
  never a silent extension of this plan;
* the invariant that holds meanwhile is unchanged: `osal_ota` boot confirmation
  (L5) is retained in every profile,
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` stays in every
  `sdkconfig.defaults*`, and a manual `idf.py flash` is the documented path
  (product TASK-507).

### Instruction for `hq_led_lamp` (product TASK-502)

> **Re-pin the `hq_platform` submodule gitlink to `1f9cdc7`** (the last commit of
> this plan; **not** the `ha-enablement-closeout` tag, which names the superseded
> `4438042`) **in TASK-502**, or to a reviewed descendant of it, and do not edit
> any tracked file inside the submodule.

What the product does after the re-pin:

1. **Transport.** Stop relying on its own `mqtt_cfg` verified apply being
   preserved across `hq_integration_init()` (that composition is the rejected
   P1 option (b)). Pass the three `/cert` paths the product already resolves
   through `hq_integration_config_t`
   (`ca_path`, `client_cert_path`, `client_key_path`) and let the adapter own
   the verified snapshot, the configuration-owner gate and the reconnect
   re-validation. The `mqtt_cfg` verified apply remains valid for the product's
   ThingsBoard profile only.
2. **Availability.** Do not register a will of its own: the adapter registers
   the availability last will (`offline`, retained, QoS 1) on
   `hq/v1/<site>/<id>/availability` before the transport starts and clears it on
   deinit. Product decision **D4** (the missing LWT) is satisfied by TASK-030.
3. **Brightness.** Publish the platform state document
   (`{"light":{"on":…,"brightness":…}, "uptime_ms":…, "state":…}`) and answer
   `set_light` / `set_brightness` in the single command handler. The platform
   discovers the dimmable `light` (G3 closed), so the product's **D2** option
   (a) — publishing its own discovery documents — would now duplicate the
   platform's documents; option (c) ("extend the platform entity set") is what
   actually happened. That is a product-plan edit, reported here and in
   "Product-plan impact", not applied in this repository.
4. **OTA.** Follow D3; nothing in this platform revision changes the OTA story.

### What this plan did not change

* `hq_thingsboard` and the ThingsBoard profile are untouched; every ThingsBoard
  suite and the `tb_*` examples still build and pass.
* `tools/layers.yml` and `tools/check_deps.py` are unchanged: the plan added no
  component, no layer edge and no new source file to a component — the new code
  lives in `hq_mqtt`, `hq_homeassistant` and the header-only `hq_integration`.
* `contracts/mqtt.asyncapi.yaml` is unchanged: the availability channel already
  described a last will (`x-hq-retained: true`, `x-hq-qos: 1`); TASK-030
  implemented what the contract said.
* No secret material is added or printed anywhere: the test certificates under
  `cert/` are the pre-existing tracked development fixture, and every generated
  key or certificate lives in a gitignored path (`cert/tls_it/`,
  `build/ha_mtls_certs/`).

## Task record (TASK-035)

| Item | Value |
| --- | --- |
| HEAD before | `094395f` (TASK-034 commit, clean worktree) |
| HEAD after | `1f9cdc7` — **the revision `hq_led_lamp` re-pins in TASK-502**. The closeout commit was `4438042` (tag `ha-enablement-closeout`); `4b0469a` recorded its hash, and `1f9cdc7` then corrected the payload-bound documentation the verification of that hash exposed. |
| Files touched | `README.md` (Home Assistant integration contract section, `CONFIG_MQTT_APP_MESSAGE_MAX_LEN`, public header table, verification/CI section), `docs/ARCHITECTURE.md` (integration composition, gate counts), `docs/CONTRACTS.md` (availability birth/will semantics), `docs/KCONFIG_GUIDE.md` (MQTT client options, negative test table), `docs/adr/0002-ha-product-enablement.md` (this closeout), `examples/smart_home_ha/README.md` (verified-transport composition, availability/will table, broker suites), `src/integrations/hq_homeassistant/README.md` (the light document no longer claims an overridden `on_command_type`; the mTLS suite), `tests/config_negative/README.md`, two new negative configurations, this record |
| New negative configurations | `tests/config_negative/homeassistant_without_mqtt.defconfig` (`HQ_INTEGRATION_HOMEASSISTANT` without `HQ_MQTT`) and `tests/config_negative/mqtt_message_bound_too_small.defconfig` (`MQTT_APP_MESSAGE_MAX_LEN` outside `512..65536`). `MQTT_APP_MESSAGE_MAX_LEN` is the only Kconfig symbol this plan introduced, so it is the only one that needed a new negative case; the Home Assistant case mirrors the existing ThingsBoard one for the second option of the same choice. Both are picked up automatically by `scripts/check_profiles.sh` and by `tests/tools/test_kconfig_symbols.py` (which is why `pytest tests/tools` reports 132 instead of 130). |
| Documentation vs. implementation | Every claim added to the documentation was checked against the tree: the `mqtts://`-requires-CA / no-TLS-on-`mqtt://` matrix is `configure_transport()` in `ha_integration.c`; the will registration is `register_availability_will()` (`offline`, QoS 1, retained, cleared on deinit); the light document is `s_entities[]` (`state_value_template`, `brightness_value_template`, `brightness_command_template`, `brightness_scale = 100`, `on_command_type` left at HA's default so the key is omitted — the previous component README showed it as `"brightness"`, which the entity set never emits, and that is corrected here); the payload bound is `HA_DISCOVERY_PAYLOAD_MAX_BYTES` = `MQTT_APP_MESSAGE_MAX_LEN` = 1536; the `hq_integration_config_t` example matches the fields of `hq_integration.h` and the environment knobs of `examples/smart_home_ha`. No unsupported claim is left: the plan does not promise an "external transport owner" mode (P1 (b)/(c) are rejected and the documentation says so), does not promise OTA (P4 is deferred and the documentation says so), and does not promise a brightness policy in the adapter (the application owns the range). The last documentation check found three size claims that could not be re-derived from the tree and one that was false (see the pin section above); `1f9cdc7` replaced all of them with measured values that `test_payload_fits_the_transport_limit()` now asserts exactly — 560 bytes for the leanest dimmable document on a typical identity, 1396 bytes for the largest document the adapter emits at contract-maximum identities, and `HA_DISCOVERY_ERR_BUFFER_TOO_SMALL` for a description with every optional key at those identities. |
| CI coverage | `.github/workflows/build.yml` already runs `scripts/check_profiles.sh` (which now includes the two new negative cases) and `python3 tools/check_deps.py --strict`; `.github/workflows/thingsboard-posix.yml` runs `scripts/validate_broker_integration_tests.sh`, which now includes the three Home Assistant broker suites. No workflow file needed a change: the new coverage is picked up by the existing entry points, and the README documents both. |
| Validation | See "Checks run / not run on the closeout commit" above; every number there was produced on this tree. |
| Next task | none — this is the last task of the plan. `hq_led_lamp` TASK-502 re-pins to `1f9cdc7` (the last commit of the plan; do not pin the `ha-enablement-closeout` tag, which names the superseded `4438042`). |
