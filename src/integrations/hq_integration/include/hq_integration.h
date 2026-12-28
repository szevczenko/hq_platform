/**
 *******************************************************************************
 * @file    hq_integration.h
 * @brief   Broker-facing integration interface (integrations layer)
 *
 * Contract between the application and the broker-facing integration built
 * into the image. The integration is the only layer that speaks an
 * integration-specific protocol (topic layout, discovery, RPC, desired-state
 * sync); everything above it, and everything it talks to, uses the small
 * transport-neutral API declared here.
 *
 * One integration per image
 * -------------------------
 * The profile selects exactly one integration with the Kconfig choice
 * HQ_INTEGRATION (NONE | THINGSBOARD | HOMEASSISTANT | NODERED). The selected
 * integration component (src/integrations/<name>) implements every function
 * declared below and provides a single, process-wide integration instance.
 * Components that are not selected are not part of the build, so the
 * application never contains two implementations and never has to choose
 * between them at run time. A profile with HQ_INTEGRATION_NONE contains no
 * implementation at all: it also never calls this API.
 *
 * The interface surface
 * ---------------------
 *   - hq_integration_init():      validate the configuration, connect and,
 *                                 when the integration owns one, start the
 *                                 initial desired-state sync.
 *   - hq_integration_publish_state(): publish the complete current state
 *                                 document of the device.
 *   - hq_integration_publish_event(): publish a discrete event of an entity.
 *   - hq_integration_on_command(): register the callback that receives
 *                                 commands from the integration.
 *   - hq_integration_publish_deferred_result(): answer a DEFERRED command
 *                                 later from the application stepping context.
 *   - hq_integration_on_controller_heartbeat(): register listeners that
 *                                 receive the game-controller heartbeat.
 *   - hq_integration_status():    query connection/readiness and counters.
 *   - hq_integration_deinit():    stop the integration and release its
 *                                 resources (symmetry for init; test and
 *                                 reconfiguration use).
 *
 * How the operations map onto Home Assistant and Node-RED
 * -------------------------------------------------------
 * The interface is deliberately limited to what every broker integration
 * needs. A new integration implements the functions and maps them as follows
 * (a fully implemented component also publishes its discovery/metadata in
 * init(), which needs no extra API):
 *
 * | Operation      | ThingsBoard                                | Home Assistant (MQTT discovery)                    | Node-RED bridge                          |
 * |----------------|--------------------------------------------|----------------------------------------------------|------------------------------------------|
 * | init           | server URL, access token, client id; MQTT  | broker URL, credentials, node id; MQTT connect     | broker URL, credentials, site/device id  |
 * |                | connect; optional desired-state sync        | and discovery config publication                   | and topic namespace in `site_id`         |
 * | publish_state  | device state document (telemetry/          | current state document, retained on the state      | current state document on the state      |
 * |                | attributes; integration decides)            | topic (`hq/v1/<site>/<id>/state`)                  | topic (`hq/v1/<site>/<id>/state`)        |
 * | on_command     | server-side RPC (`rpc/request/<id>`) and    | `hq/v1/<site>/<id>/cmd/<name>` subscription        | same command topic contract              |
 * |                | shared-attribute updates                    |                                                    |                                          |
 * | status         | MQTT state; READY once connected             | MQTT state; READY after discovery is published      | MQTT state; READY once connected        |
 *
 * The caller supplies a complete JSON object to publish_state() and receives
 * a command name plus a JSON payload in the command callback. No integration
 * specific header, topic or credential type crosses this boundary, which is
 * what lets the profile swap ThingsBoard for Home Assistant or Node-RED
 * without touching the application.
 *
 * The entity set of a device
 * -------------------------
 * The application describes its entities (sensors, binary sensors, lights) in
 * hq_integration_config_t::entities and publishes a state document that
 * contains the members those entities read. A broker integration turns the
 * description into its own model (Home Assistant: one MQTT discovery document
 * per entity) before the first state arrives. The platform fixes no entity
 * set: a lamp, a puzzle node and a machine controller each describe their own.
 * The commands of an entity arrive through hq_integration_on_command() like
 * any other command.
 *
 * Threading and lifetime
 * ----------------------
 * The API is called from the application context. Command callbacks run in
 * the integration/transport context (the MQTT event loop for the broker
 * integrations): they must not block, must not call back into this API and
 * must copy everything they need before returning. The command payload and
 * name are only valid for the duration of the callback. The response buffer
 * passed to the callback is owned by the integration and is cleared before
 * every call.
 *
 * @note Application code includes this header, never an integration-specific
 *       header (`tb_*.h` belongs to the ThingsBoard component and its own
 *       examples).
 *******************************************************************************
 */

#ifndef HQ_INTEGRATION_H
#define HQ_INTEGRATION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Bounds                                                                    */
/* ------------------------------------------------------------------------- */

/** Maximum length (without NUL) of a configuration string. */
#define HQ_INTEGRATION_ENDPOINT_MAX_LEN 128u
#define HQ_INTEGRATION_ID_MAX_LEN 64u
#define HQ_INTEGRATION_CREDENTIAL_MAX_LEN 128u
#define HQ_INTEGRATION_NAME_MAX_LEN 64u
#define HQ_INTEGRATION_SITE_MAX_LEN 64u
/** Maximum length (without NUL) of one TLS material path. */
#define HQ_INTEGRATION_CERT_PATH_MAX_LEN 128u

/** Recommended upper bound of one state document accepted by the adapters. */
#define HQ_INTEGRATION_STATE_MAX_BYTES 4096u

/** Maximum command name length (without NUL) delivered to the callback. */
#define HQ_INTEGRATION_COMMAND_NAME_MAX_LEN 48u

/** Size of the response buffer an adapter passes to the command callback. */
#define HQ_INTEGRATION_RESPONSE_MAX_BYTES 256u

/** Child devices one gateway can represent (see hq_integration_add_child()). */
#define HQ_INTEGRATION_CHILDREN_MAX 8u

/** Entities one device can describe (see hq_integration_entity_t). */
#define HQ_INTEGRATION_ENTITIES_MAX 8u

/** Maximum length (without NUL) of an entity id and of a command name. */
#define HQ_INTEGRATION_ENTITY_ID_MAX_LEN 32u

/** Maximum length (without NUL) of a dotted path into the state document. */
#define HQ_INTEGRATION_PATH_MAX_LEN 48u

/* ------------------------------------------------------------------------- */
/* Result codes                                                              */
/* ------------------------------------------------------------------------- */

/**
 * @brief Result of an integration operation.
 *
 * Negative values are errors, #HQ_INTEGRATION_OK is success.
 */
typedef enum hq_integration_result {
	HQ_INTEGRATION_OK = 0,
	/** A required argument is NULL, empty or longer than its limit. */
	HQ_INTEGRATION_ERR_INVALID_ARGUMENT = -1,
	/** The integration has not been initialized. */
	HQ_INTEGRATION_ERR_NOT_INITIALIZED = -2,
	/** hq_integration_init() was called twice without a deinit. */
	HQ_INTEGRATION_ERR_ALREADY_INITIALIZED = -3,
	/** There is no transport to publish on (not connected yet). */
	HQ_INTEGRATION_ERR_NOT_CONNECTED = -4,
	/** The operation is not supported by the selected integration. */
	HQ_INTEGRATION_ERR_UNSUPPORTED = -5,
	/** The integration ran out of its own resources. */
	HQ_INTEGRATION_ERR_NO_RESOURCE = -6,
	/** The transport or the integration rejected the operation. */
	HQ_INTEGRATION_ERR_TRANSPORT = -7
} hq_integration_result_t;

/* ------------------------------------------------------------------------- */
/* Entities                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * @brief What kind of thing an entity is. The broker integrations map the
 *        kind to their own model (Home Assistant: the discovery component);
 *        ThingsBoard ignores entities.
 */
typedef enum hq_integration_entity_kind {
	/** A read-only value (number or string) taken from the state document. */
	HQ_INTEGRATION_ENTITY_SENSOR = 0,
	/** A read-only on/off value: a string member compared with @c on_value. */
	HQ_INTEGRATION_ENTITY_BINARY_SENSOR,
	/**
	 * A light: a boolean member of the state document plus an on/off
	 * command, and optionally a level and a colour with their own members
	 * and commands.
	 */
	HQ_INTEGRATION_ENTITY_LIGHT
} hq_integration_entity_kind_t;

/**
 * @brief Integration-neutral description of one entity of the device.
 *
 * The application describes itself once, at init. A *path* is a dotted path
 * into the state document published with hq_integration_publish_state():
 * `"light.on"` names the member `on` of the object `light`. A *command* is the
 * `<name>` of `hq/v1/<site>/<id>/cmd/<name>`; it arrives through
 * hq_integration_on_command() as a JSON object whose shape the application
 * and the broker agree on (for the level and the colour of a light, see the
 * member documentation).
 *
 * Ids and command names consist of `a-z`, `0-9` and `_`; paths of letters,
 * digits, `_` and single dots. Strings are not copied: the descriptors and
 * their strings must stay valid until hq_integration_deinit() (a `static
 * const` array is the usual form).
 */
typedef struct hq_integration_entity {
	/** Unique id of the entity within the device. Required. */
	const char *id;
	/** Human-readable name. Required. */
	const char *name;
	hq_integration_entity_kind_t kind;

	/**
	 * Required for every kind. SENSOR: the value. BINARY_SENSOR: a string
	 * member compared with @c on_value. LIGHT: a boolean member (on/off).
	 */
	const char *state_path;
	/** BINARY_SENSOR: the string value that means "on". Required there. */
	const char *on_value;
	/** SENSOR: unit of measurement. Optional. */
	const char *unit;
	/** SENSOR: class of the value (for example "energy"). Optional. The Home
	 *  Assistant adapter ignores it on a binary sensor. */
	const char *device_class;
	/** SENSOR: "measurement" for a value that moves, NULL otherwise. */
	const char *state_class;

	/** LIGHT: on/off command; the payload is `{"payload":"ON"|"OFF"}` or
	 *  `{"on":true|false}`. Required for a light. */
	const char *command;
	/**
	 * LIGHT, optional level (brightness): the number member @c level_path,
	 * 0..@c level_max, and the command @c level_command whose payload is
	 * `{"brightness":0..level_max}`. All three, or none.
	 */
	const char *level_path;
	const char *level_command;
	int32_t level_max; /**< 1 .. 65535 */
	/**
	 * LIGHT, optional colour: the array member @c color_path `[r,g,b]` and
	 * the command @c color_command whose payload is
	 * `{"red":0..255,"green":0..255,"blue":0..255}`. Both, or none.
	 */
	const char *color_path;
	const char *color_command;
} hq_integration_entity_t;

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

/**
 * @brief Integration configuration passed to hq_integration_init().
 *
 * All strings are UTF-8, NUL-terminated and owned by the caller; the
 * integration copies what it needs during init(), so the structure and its
 * strings may be released as soon as init() returns. Optional fields are
 * marked as such and may be NULL (or empty) when the integration does not
 * need them.
 */
typedef struct hq_integration_config {
	/**
	 * Broker or server URI. Required.
	 *
	 * Examples: "mqtt://broker.local:1883" (Home Assistant, Node-RED),
	 * "mqtts://thingsboard.local:8883" (ThingsBoard). The scheme selects
	 * the transport security policy of the integration; the selected
	 * integration validates it and reports
	 * #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for a URI it cannot use.
	 */
	const char *endpoint;

	/**
	 * Identity of this device inside the integration. Required.
	 *
	 * ThingsBoard uses it as the MQTT client id; Home Assistant and
	 * Node-RED use it as the `<device_id>` part of the `hq/v1/...` topic
	 * namespace and as the discovery node id.
	 */
	const char *integration_id;

	/**
	 * Credential presented to the integration. Optional.
	 *
	 * ThingsBoard: the device access token. Home Assistant / Node-RED: the
	 * MQTT password (the user name is the integration id unless the
	 * integration documents otherwise). NULL or "" selects an
	 * unauthenticated session.
	 */
	const char *credential;

	/** Human-readable device name used in metadata/discovery. Optional. */
	const char *device_name;

	/**
	 * Site namespace of the topic contract (`hq/v1/<site_id>/...`).
	 * Optional; broker integrations that use the HQ topic contract default
	 * to "default" when it is NULL or empty. Ignored by ThingsBoard.
	 */
	const char *site_id;

	/**
	 * Room namespace of the game-controller heartbeat topic
	 * (`hq/v1/<site_id>/<room_id>/gm/heartbeat`). Optional; the Node-RED
	 * integration reads the controller heartbeat from its own room
	 * subtree. Ignored by integrations without the heartbeat.
	 */
	const char *room_id;

	/**
	 * Device contract identifier (`device_type` of the `meta` payload).
	 * Optional: the device contract the firmware was built from, for
	 * example `er_multi_io`. Used by integrations that publish `meta`.
	 */
	const char *device_type;

	/**
	 * Revision of the device contract (`contract_rev` of the `meta`
	 * payload), the 8 hex digits of `HQ_CONTRACT_<ID>_REV`. Optional.
	 */
	const char *contract_rev;

	/**
	 * Firmware version (`fw_version` of the `meta` payload). Optional.
	 */
	const char *fw_version;

	/**
	 * JSON array of the entity instances of the `meta` payload
	 * (`[{"id":...,"type":...,"name":...}]`, the value of
	 * `HQ_CONTRACT_<ID>_META_ENTITIES_JSON`). Optional; NULL describes the
	 * same entity set as NULL `entities`.
	 */
	const char *meta_entities_json;

	/**
	 * MQTT keep-alive in seconds. Optional; 0 selects the integration
	 * default (60 s), which is what every shipped adapter uses.
	 */
	uint16_t keepalive_sec;

	/**
	 * Path of the PEM CA bundle that verifies the broker.
	 *
	 * Required for an `mqtts://` endpoint and rejected for an `mqtt://` one
	 * (`HQ_INTEGRATION_ERR_INVALID_ARGUMENT`); NULL/empty means "no TLS
	 * material", which is what a plaintext session needs. The integration
	 * hands the path to the verified-transport apply, so the trust anchor
	 * is always the caller's CA and hostname verification always runs - the
	 * contract has no way to lower verification.
	 *
	 * The form of the path is the transport's: the verified apply accepts a
	 * `/cert/...` path inside the device certificate store (it rejects a
	 * relative path or one containing `..`). See "Verified TLS transport".
	 */
	const char *ca_path;

	/**
	 * Path of the PEM client certificate (mutual TLS). Optional, and only
	 * valid together with @ref client_key_path; a half-specified pair, or
	 * client material on an `mqtt://` endpoint, is rejected with
	 * `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`.
	 */
	const char *client_cert_path;

	/**
	 * Path of the PEM client private key (mutual TLS). Optional, and only
	 * valid together with @ref client_cert_path. The integration copies the
	 * path (never the key material) into the transport configuration.
	 */
	const char *client_key_path;

	/**
	 * Entities of the device. Optional; NULL/0 describes none (the device
	 * still publishes its state and receives commands). Home Assistant
	 * publishes one discovery document per entity; ThingsBoard ignores
	 * them. An invalid entity (see hq_integration_entity_t) makes init()
	 * return #HQ_INTEGRATION_ERR_INVALID_ARGUMENT. The array must stay
	 * valid until hq_integration_deinit().
	 */
	const hq_integration_entity_t *entities;
	size_t entity_count; /**< At most #HQ_INTEGRATION_ENTITIES_MAX */
} hq_integration_config_t;

/* ------------------------------------------------------------------------- */
/* Verified TLS transport                                                    */
/* ------------------------------------------------------------------------- */

/*
 * The broker integrations of this platform run over a *verified* TLS session
 * or over plaintext - never over an unverified TLS session. An integration
 * that speaks TLS (Home Assistant, Node-RED, ThingsBoard) applies
 *
 *     endpoint      -> the broker address,
 *     integration_id-> the MQTT client id (and, for the HQ topic contract,
 *                      the MQTT user name),
 *     credential    -> the MQTT password,
 *     ca_path       -> the trust anchor,
 *     client_cert_path / client_key_path -> the mTLS identity (optional),
 *
 * through the transport's verified-apply path, which
 *
 *   1. turns TLS on and clears any "skip verification" setting, so hostname
 *      and CA verification of the broker certificate always run;
 *   2. resolves the CA and (optional) client certificate/key from the paths
 *      and rejects the apply when any of them cannot be read;
 *   3. records the applied values as the *verified snapshot* and registers the
 *      configuration-owner validation callback with the transport, so every
 *      later reconnect is re-validated against that same snapshot and a
 *      generic config mutation can never put the session back on an
 *      unverified transport.
 *
 * Consequences of that contract:
 *
 *   - `mqtts://` without `ca_path` is `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`.
 *     There is no "encrypted but unverified" mode: an endpoint that asks for
 *     TLS without a trust anchor is a misconfiguration, not a fallback.
 *   - TLS material on an `mqtt://` endpoint is `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`
 *     as well (a CA or a client identity that the session cannot use).
 *   - A missing, unreadable or invalid certificate is a *configuration* error
 *     and is reported as `HQ_INTEGRATION_ERR_INVALID_ARGUMENT`; init fails
 *     without leaving a half-applied transport or a registered gate behind.
 *   - An `mqtt://` endpoint keeps the plaintext behaviour exactly as before:
 *     address, client id, user name and password are applied and TLS stays
 *     off. A consumer that passes no TLS material at all therefore behaves
 *     unchanged, whatever the scheme. Such a session is not a verified owner,
 *     so it also closes any verified snapshot a previous session left behind
 *     (including its fail-closed reconnect gate): a plaintext session must not
 *     inherit a snapshot of a device that is no longer running, and a stale
 *     gate would otherwise refuse the session's own apply-config reconnect.
 *
 * The integration is the single owner of that snapshot: the values it applies
 * come from the configuration above, and a second init() re-applies them. A
 * caller that installed a verified snapshot of its own *before* init() (the
 * product-side "external transport owner" composition) is replaced by the
 * adapter's snapshot; that composition is a documented reject, so a product
 * must pass its certificate paths through this configuration instead of
 * applying them itself.
 */

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * @brief One command received from the integration.
 *
 * The structure and the strings it points at are valid only for the duration
 * of the callback; copy what is needed.
 */
typedef struct hq_integration_command {
	/**
	 * Command/method name (NUL-terminated, bounded by
	 * #HQ_INTEGRATION_COMMAND_NAME_MAX_LEN).
	 *
	 * ThingsBoard: the server-side RPC method. Home Assistant / Node-RED:
	 * the `<name>` part of `hq/v1/<site>/<id>/cmd/<name>`.
	 */
	const char *name;

	/**
	 * JSON payload of the command (NUL-terminated object). Never NULL;
	 * an empty command carries "{}".
	 */
	const char *payload_json;

	/**
	 * Correlation id of the command, or 0 when the integration has no
	 * request/response correlation. ThingsBoard: the RPC request id, which
	 * the adapter echoes in the RPC response topic.
	 */
	uint32_t request_id;

	/**
	 * Opaque token for a result published after this callback returns. It is
	 * NULL when the integration does not support deferred results. A callback
	 * returning #HQ_INTEGRATION_COMMAND_DEFERRED must copy this token; the
	 * integration keeps it valid until hq_integration_publish_deferred_result()
	 * consumes it, the integration is deinitialized or the integration gives
	 * up waiting for it (the Node-RED bridge answers `timeout`; the late
	 * completion is then refused and publishes nothing). The other command
	 * members retain their callback-only lifetime.
	 */
	void *defer_token;
} hq_integration_command_t;

/**
 * @brief Outcome of a command callback.
 */
typedef enum hq_integration_command_result {
	/**
	 * The command is not handled. The response buffer is ignored; what the
	 * integration answers is part of its own contract (the Node-RED bridge
	 * answers `unknown_command`, others send no response).
	 */
	HQ_INTEGRATION_COMMAND_UNHANDLED = 0,
	/** The command was executed; the response buffer is the result. */
	HQ_INTEGRATION_COMMAND_ACCEPTED,
	/** The command was rejected; the response buffer carries the reason. */
	HQ_INTEGRATION_COMMAND_REJECTED,
	/** Execution is pending; publish the result later with its defer_token. */
	HQ_INTEGRATION_COMMAND_DEFERRED
} hq_integration_command_result_t;

/**
 * @brief Command handler registered with hq_integration_on_command().
 *
 * Runs in the integration/transport context: must not block and must not call
 * back into this API. The response buffer has
 * #HQ_INTEGRATION_RESPONSE_MAX_BYTES bytes and is cleared before the call.
 * When the callback returns #HQ_INTEGRATION_COMMAND_ACCEPTED or
 * #HQ_INTEGRATION_COMMAND_REJECTED, a non-empty response buffer is published
 * as the JSON result of the command; an empty buffer selects the integration
 * default ("{}" for accepted, an error object for rejected). Returning
 * #HQ_INTEGRATION_COMMAND_DEFERRED publishes nothing and ignores the response
 * buffer; the application later calls
 * hq_integration_publish_deferred_result() from its stepping context.
 *
 * @param[in]  command       The command being delivered (valid only now).
 * @param[out] response_json Buffer for the JSON response (may stay empty).
 * @param[in]  response_size Size of @p response_json.
 * @param[in]  user_data     Pointer supplied to hq_integration_on_command().
 *
 * @return The command result.
 */
typedef hq_integration_command_result_t (*hq_integration_command_fn_t)(
	const hq_integration_command_t *command, char *response_json,
	size_t response_size, void *user_data);

/* ------------------------------------------------------------------------- */
/* Child devices (gateway)                                                   */
/* ------------------------------------------------------------------------- */

/**
 * @brief A logical device behind the gateway, for example a puzzle node.
 *
 * The child has its own entities, state document, availability and command
 * namespace (`hq/v1/<site>/<child id>/...`); the gateway device stays the
 * single broker session. Strings and the entity array are not copied and must
 * stay valid until hq_integration_remove_child() or hq_integration_deinit().
 */
typedef struct hq_integration_child {
	/** Device id: lower-case `a-z`, `0-9`, `_`, `-`, at most
	 *  #HQ_INTEGRATION_ID_MAX_LEN characters. Unique, and different from the
	 *  gateway's integration id. */
	const char *id;
	/** Human-readable name. Required. */
	const char *name;
	const hq_integration_entity_t *entities;
	size_t entity_count;
	/** Device contract identifier (`device_type` of the child's `meta`).
	 *  Optional. */
	const char *device_type;
	/** Contract revision (`contract_rev` of the child's `meta`). Optional. */
	const char *contract_rev;
	/** Firmware version (`fw_version` of the child's `meta`). Optional. */
	const char *fw_version;
	/** JSON array of the child's entity instances for the `meta` payload
	 *  (see hq_integration_config_t::meta_entities_json). Optional. */
	const char *meta_entities_json;
	/** The gateway cannot decode this child's product; meta carries
	 *  `"unsupported": true` and entities is empty. */
	bool unsupported;
	/** The gateway knows this child's product but not its contract
	 *  revision: meta carries `"revision_mismatch": true` beside the entities
	 *  of the gateway's contract; no state or events follow. */
	bool revision_mismatch;
} hq_integration_child_t;

/**
 * @brief Command handler for the children.
 *
 * Same contract as #hq_integration_command_fn_t; @p device_id names the child
 * the command is addressed to.
 */
typedef hq_integration_command_result_t (*hq_integration_child_command_fn_t)(
	const char *device_id, const hq_integration_command_t *command,
	char *response_json, size_t response_size, void *user_data);

/* ------------------------------------------------------------------------- */
/* Status                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * @brief Connection/readiness state of the integration.
 */
typedef enum hq_integration_connection {
	/** Not initialized, or the integration is stopped. */
	HQ_INTEGRATION_CONNECTION_OFFLINE = 0,
	/** Initialized and connecting/reconnecting the transport. */
	HQ_INTEGRATION_CONNECTION_CONNECTING,
	/**
	 * Transport up, initial desired-state synchronization in progress
	 * (ThingsBoard). Integrations without a sync phase skip this state.
	 */
	HQ_INTEGRATION_CONNECTION_SYNCHRONIZING,
	/**
	 * Transport up and the integration is ready for state publication and
	 * command delivery (a synchronization, when the integration has one,
	 * has completed).
	 */
	HQ_INTEGRATION_CONNECTION_READY
} hq_integration_connection_t;

/**
 * @brief Snapshot returned by hq_integration_status().
 */
typedef struct hq_integration_status {
	/** Current connection/readiness state. */
	hq_integration_connection_t connection;
	/** Is the integration initialized (hq_integration_init() succeeded)? */
	bool initialized;
	/** Is a command handler registered? */
	bool command_handler_set;
	/** Last error reported by the integration; 0 when the last call succeeded. */
	int32_t last_error;
	/** State documents successfully published since init(). */
	uint32_t published_states;
	/** Commands delivered to the handler since init(). */
	uint32_t received_commands;
	/**
	 * Subscriptions of the integration the broker currently refuses (for
	 * example by an ACL); an integration that does not track them reports 0.
	 */
	uint32_t refused_subscriptions;
} hq_integration_status_t;

/* ------------------------------------------------------------------------- */
/* The state document                                                        */
/* ------------------------------------------------------------------------- */

/*
 * The state document
 * ------------------
 *
 * hq_integration_publish_state() takes the *whole* state of the device as one
 * JSON object. The paths of the entity descriptors name members of that
 * object: for a light described with `state_path` "light.on" and `level_path`
 * "light.brightness" the document is
 *
 *     { "light": { "on": true, "brightness": 42 }, "uptime_ms": 1234 }
 *
 * A member the document omits is reported as unknown by Home Assistant until
 * the next publication carries it. The members are read-only for the
 * integration: nothing in the state document commands the device. A payload
 * outside the range of an entity (for example a level above `level_max`) is
 * rejected by the application: the handler answers
 * HQ_INTEGRATION_COMMAND_REJECTED with the reason in the response buffer and
 * the integration publishes it on `.../cmd/<name>/res`. The device must not
 * clamp silently: Home Assistant would show the value it asked for and the
 * next state publication would correct it.
 *
 * The integration is thin: it forwards the command payload and relays the
 * answer. The reference entity set of the smart-home examples (a dimmable or
 * RGB light, an uptime sensor and an online binary sensor) lives in
 * examples/common/smart_home_entities.h, not in the platform.
 */

/* ------------------------------------------------------------------------- */
/* API                                                                       */
/* ------------------------------------------------------------------------- */

/**
 * @brief Initialize and start the selected integration.
 *
 * Validates @p config, copies it, opens the transport connection and, when
 * the integration owns a desired-state sync, starts it. The call returns as
 * soon as the connection has been requested; the transport may still be
 * connecting. A command handler registered with hq_integration_on_command()
 * is subscribed as soon as the transport becomes usable.
 *
 * @param[in] config Non-NULL configuration; @c endpoint and
 *                   @c integration_id are required. For an `mqtts://`
 *                   endpoint @c ca_path is required as well, and the three
 *                   TLS fields must be absent on an `mqtt://` endpoint (see
 *                   "Verified TLS transport").
 *
 * @return #HQ_INTEGRATION_OK on success,
 *         #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for a missing/too long field,
 *         for TLS material the endpoint cannot use, for an `mqtts://`
 *         endpoint without a CA, or for a certificate the transport could
 *         not resolve,
 *         #HQ_INTEGRATION_ERR_ALREADY_INITIALIZED when already started,
 *         #HQ_INTEGRATION_ERR_TRANSPORT when the transport rejected the
 *         connection request.
 */
hq_integration_result_t
hq_integration_init(const hq_integration_config_t *config);

/**
 * @brief Stop the integration and release its resources.
 *
 * Idempotent. Afterwards the state is #HQ_INTEGRATION_CONNECTION_OFFLINE and
 * every other API call except hq_integration_status() and a fresh
 * hq_integration_init() returns #HQ_INTEGRATION_ERR_NOT_INITIALIZED. A
 * previously registered command handler is dropped.
 */
void hq_integration_deinit(void);

/**
 * @brief Publish the complete current state of the device.
 *
 * @p state_json is a NUL-terminated JSON object. The whole document is the
 * state: the integration maps it to its own representation (ThingsBoard
 * telemetry/attributes, Home Assistant retained state topic, Node-RED state
 * topic). Publication requires a usable transport; an integration that
 * buffers offline state documents may accept them, but the shipped adapters
 * return #HQ_INTEGRATION_ERR_NOT_CONNECTED instead of losing data silently.
 *
 * The broker integrations read the members the entity descriptors name (see
 * "The state document"), so the document has to contain them.
 *
 * @param[in] state_json JSON object; NULL is rejected. The adapter copies or
 *                       publishes it synchronously.
 *
 * @return #HQ_INTEGRATION_OK on success,
 *         #HQ_INTEGRATION_ERR_NOT_INITIALIZED before init,
 *         #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for a NULL document,
 *         #HQ_INTEGRATION_ERR_NOT_CONNECTED while the transport is down,
 *         #HQ_INTEGRATION_ERR_TRANSPORT when the publication failed.
 */
hq_integration_result_t hq_integration_publish_state(const char *state_json);

/**
 * @brief Register (or remove) the command handler.
 *
 * Only one handler exists at a time; a second call replaces the previous one.
 * Passing a NULL @p handler removes it and stops the command subscription, so
 * the integration delivers no further commands.
 *
 * @param[in] handler   Command handler, or NULL to unregister.
 * @param[in] user_data Opaque pointer passed back to @p handler.
 *
 * @return #HQ_INTEGRATION_OK on success,
 *         #HQ_INTEGRATION_ERR_NOT_INITIALIZED before init,
 *         #HQ_INTEGRATION_ERR_TRANSPORT when the command subscription could
 *         not be established (the handler stays registered and the
 *         subscription is retried on the next connection event).
 */
hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data);

/**
 * @brief Publish the result of a command whose callback returned DEFERRED.
 *
 * Called from the application stepping context, never from the command
 * callback. @p defer_token is the opaque value copied from
 * hq_integration_command_t::defer_token and is consumed by this call, except
 * when it returns #HQ_INTEGRATION_ERR_NOT_CONNECTED,
 * #HQ_INTEGRATION_ERR_TRANSPORT or #HQ_INTEGRATION_ERR_NO_RESOURCE: the result
 * was not sent, the token stays valid and the call can be repeated.
 * @p result must be ACCEPTED or REJECTED. @p response_json has the same JSON
 * and #HQ_INTEGRATION_RESPONSE_MAX_BYTES bounds as the synchronous response
 * buffer; NULL or "" selects the integration default.
 *
 * @return #HQ_INTEGRATION_OK when the result was accepted for publication,
 *         #HQ_INTEGRATION_ERR_NOT_INITIALIZED before init or after deinit,
 *         #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for an unknown/consumed token,
 *         an invalid result or an overlong response,
 *         #HQ_INTEGRATION_ERR_UNSUPPORTED when the integration has no deferred
 *         result channel, or a transport error when publication failed.
 */
hq_integration_result_t hq_integration_publish_deferred_result(
	void *defer_token, hq_integration_command_result_t result,
	const char *response_json);

/**
 * @brief Publish a discrete event of one entity.
 *
 * @p entity names the entity instance, @p name the event identifier from the
 * entity contract, and @p data_json the optional JSON object of the event
 * data (NULL or "" publishes no data). Events are never retained.
 *
 * @return #HQ_INTEGRATION_OK on success,
 *         #HQ_INTEGRATION_ERR_NOT_INITIALIZED before init,
 *         #HQ_INTEGRATION_ERR_INVALID_ARGUMENT for a NULL/empty argument or
 *         a malformed data document,
 *         #HQ_INTEGRATION_ERR_NOT_CONNECTED while the transport is down,
 *         #HQ_INTEGRATION_ERR_UNSUPPORTED when the selected integration has
 *         no event channel,
 *         #HQ_INTEGRATION_ERR_TRANSPORT when the publication failed.
 */
hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json);

/**
 * @brief Callback registered with hq_integration_on_controller_heartbeat().
 *
 * Runs in the integration/transport context: must not block and must not call
 * back into this API.
 *
 * @param[in] ts_ms     Controller timestamp in milliseconds since the Unix
 *                      epoch (`ts` of the heartbeat payload).
 * @param[in] seq       Heartbeat sequence number (`seq` of the payload).
 * @param[in] user_data Pointer supplied to
 *                      hq_integration_on_controller_heartbeat().
 */
typedef void (*hq_integration_heartbeat_fn_t)(uint64_t ts_ms, uint32_t seq,
					      void *user_data);

#define HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX 4u

/**
 * @brief Register a game-controller heartbeat listener.
 *
 * Up to #HQ_INTEGRATION_HEARTBEAT_LISTENERS_MAX handler/user-data pairs can be
 * registered independently. Registering the same pair again is idempotent.
 * Passing a NULL @p handler removes all listeners. The Node-RED integration
 * subscribes to `hq/v1/<site_id>/<room_id>/gm/heartbeat` and delivers every
 * heartbeat; integrations without the topic contract return
 * #HQ_INTEGRATION_ERR_UNSUPPORTED.
 *
 * @param[in] handler   Heartbeat handler, or NULL to remove all listeners.
 * @param[in] user_data Opaque pointer passed back to @p handler.
 *
 * @return #HQ_INTEGRATION_OK on success,
 *         #HQ_INTEGRATION_ERR_NOT_INITIALIZED before init,
 *         #HQ_INTEGRATION_ERR_NO_RESOURCE when the listener table is full,
 *         #HQ_INTEGRATION_ERR_UNSUPPORTED when the selected integration does
 *         not consume the controller heartbeat.
 */
hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data);

/**
 * @brief Remove only the listener with the given handler/user-data pair.
 *
 * The Node-RED integration returns only when no call of the removed listener
 * is running, so @p user_data may be released afterwards; the caller must
 * therefore not hold a lock the listener takes. The same holds for removing
 * all listeners with a NULL handler. A removal made from within a heartbeat
 * listener does not wait.
 */
hq_integration_result_t
hq_integration_off_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
					void *user_data);

/**
 * @brief Add a child device behind the gateway.
 *
 * The child is announced (discovery) when the session is up and again on every
 * reconnect, and starts OFFLINE: availability of a child is driven by the
 * application (hq_integration_set_child_online(), typically from the node
 * heartbeat on the field bus), never by the MQTT last will, which covers the
 * gateway only (so children stay "available" in Home Assistant if the gateway
 * dies; the application should mark them offline when it can). The
 * announcement documents are posted from the calling thread and from the
 * reconnect callback of the transport; one that does not fit the bounded
 * transport queue stays pending and is retried by a periodic OSAL timer (and
 * the next API call) until it fits. Child calls and add/remove must come from
 * one application thread. In Home Assistant the child is its own device
 * linked to the gateway (`via_device`). At most #HQ_INTEGRATION_CHILDREN_MAX
 * children; how their commands are subscribed is up to the integration (see
 * hq_integration_on_child_command()).
 *
 * @return #HQ_INTEGRATION_OK, #HQ_INTEGRATION_ERR_NOT_INITIALIZED,
 *         #HQ_INTEGRATION_ERR_INVALID_ARGUMENT (bad or duplicate id or
 *         entities), #HQ_INTEGRATION_ERR_NO_RESOURCE (table full) or
 *         #HQ_INTEGRATION_ERR_UNSUPPORTED (integration without child devices,
 *         for example ThingsBoard, whose gateway API is not implemented).
 */
hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child);

/**
 * @brief Remove a child: publishes `offline`, then clears its retained `meta`,
 *        `availability` and `state` topics with empty retained payloads.
 *
 * The offline publication is the prerequisite of every clear: a clear that was
 * accepted before the offline marker would leave a consumer that reconnects in
 * between with the cleared topic and no `offline` that explains it, so the
 * ordered cleanup stops at the first refused publication and a retry starts
 * over with `offline`. The cleanup is retried autonomously (a periodic timer)
 * and from the next reconnect or API call when the session is down or the
 * transport queue is full; the child is logically removed at once, and the
 * call reports `HQ_INTEGRATION_ERR_NOT_CONNECTED` or
 * `HQ_INTEGRATION_ERR_TRANSPORT` while cleanup publications are still to be
 * queued. #HQ_INTEGRATION_OK means all of them are queued; an implementation
 * may still hold the child's slot until the broker acknowledged them, and
 * send them again when the session dropped first.
 */
hq_integration_result_t hq_integration_remove_child(const char *device_id);

/**
 * @brief Mark a child online or offline (availability message).
 *
 * Published when connected, retained, and republished with the discovery
 * after a reconnect: the broker last will covers the gateway only, so the
 * availability of every child belongs to the re-announcement of each
 * reconnect.
 */
hq_integration_result_t
hq_integration_set_child_online(const char *device_id, bool online);

/** @brief Publish the state document of a child (see hq_integration_publish_state()). */
hq_integration_result_t
hq_integration_publish_child_state(const char *device_id,
				   const char *state_json);

/**
 * @brief Publish a discrete event of one entity of a child device.
 *
 * Same contract as hq_integration_publish_event(), addressed to the child
 * @p device_id (see hq_integration_add_child()).
 */
hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json);

/**
 * @brief Register the command handler of the children, or NULL to unregister.
 */
hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data);

/**
 * @brief Query the current status.
 *
 * Safe to call before init() and after deinit(); in both cases the snapshot
 * reports #HQ_INTEGRATION_CONNECTION_OFFLINE and initialized=false. The call
 * never blocks and only reads a snapshot: it does not flush announcements that
 * were left pending by a full transport queue - a periodic timer of the
 * integration retries those without any API call.
 *
 * @param[out] out_status Non-NULL snapshot to fill.
 *
 * @return #HQ_INTEGRATION_OK on success,
 *         #HQ_INTEGRATION_ERR_INVALID_ARGUMENT when @p out_status is NULL.
 */
hq_integration_result_t
hq_integration_status(hq_integration_status_t *out_status);

#ifdef __cplusplus
}
#endif

#endif /* HQ_INTEGRATION_H */
