/*
 * smart_home_ha — Home Assistant (MQTT discovery) example.
 *
 * The example is the reference image of the `smart_home_ha` profile
 * (defconfig/smart_home_ha.defconfig) and demonstrates the application side of
 * a Home Assistant device:
 *
 *   - the integration-neutral contract hq_integration.h: the application never
 *     includes a Home Assistant header, it publishes a state document and
 *     receives commands,
 *   - the Home Assistant integration (hq_homeassistant): discovery documents,
 *     the retained state topic, the availability topic and the command
 *     subscription,
 *   - the application state machine (hq_app_state) driven by the profile
 *     lifecycle gates NETWORK, (PROVISIONING) and TLS.
 *
 * Boot sequence and gates
 * -----------------------
 *   1. the supervisor starts the state machine (BOOT -> FILESYSTEM),
 *   2. the filesystem/storage bootstrap result is delivered (FS_OK),
 *   3. the product configuration is validated (CONFIG_OK),
 *   4. the network stage waits for the Wi-Fi link; while no usable credential
 *      exists the provisioning gate keeps the device in PROVISIONING,
 *   5. the TLS gate waits for a ready broker session (the integration is
 *      READY once its discovery documents have been published),
 *   6. the device is ONLINE and publishes its state document.
 *
 * Every gate is advanced by polling from the single supervisor loop, which is
 * also the only caller of hq_app_state_poll(). A gate the profile disables
 * simply disappears from the sequence; the SYNC gate of the ThingsBoard
 * profile is one of them, because the Home Assistant integration has no
 * desired-state synchronization phase.
 *
 * State document and commands
 * ---------------------------
 * Once ONLINE the example publishes
 *
 *   {"light":{"on":true,"brightness":42},"uptime_ms":1234,
 *    "state":"online","reason":"timer"}
 *
 * on hq/v1/<site_id>/<node_id>/state, and again whenever the light changes and
 * on every publication period. The Home Assistant discovery documents of the
 * integration read the same members (`light.on`, `light.brightness`,
 * `uptime_ms`, `state`), so the device appears in Home Assistant without a line
 * of discovery code here: one dimmable `light` entity, not an on/off switch
 * plus a separate brightness widget.
 *
 * The light has two commands, and both answer on
 * hq/v1/<site_id>/<node_id>/cmd/<name>/res:
 *
 *   - `set_light` carries `{"on":true|false}` (the discovery document templates
 *     Home Assistant's ON/OFF into that object, and a raw ON/OFF is delivered
 *     as `{"payload":"ON"}`);
 *   - `set_brightness` carries `{"brightness":0..100}` (the payload of
 *     `brightness_command_template`), the documented lamp range
 *     (SMART_HOME_BRIGHTNESS_MAX). A brightness of 0 switches the
 *     lamp off, any other value switches it on; a value outside the range is
 *     rejected with the reason in the response instead of being clamped.
 *
 * Host (POSIX) build
 * ------------------
 * A POSIX host has neither Wi-Fi hardware nor a provisioning portal, so the
 * network and provisioning gates are simulated with a deterministic link-up
 * delay, while the MQTT client connects to a real broker (default
 * mqtt://127.0.0.1:1883, overridable with HQ_SMART_HOME_HA_BROKER_URL).
 *
 * Runtime knobs (POSIX test harness; the defaults fit the ESP build)
 * ------------------------------------------------------------------
 *   HQ_SMART_HOME_HA_BROKER_URL    broker URL (default mqtt://127.0.0.1:1883)
 *   HQ_SMART_HOME_HA_NODE_ID       integration id / discovery node id
 *   HQ_SMART_HOME_HA_SITE_ID       site namespace of the topic contract
 *   HQ_SMART_HOME_HA_CA_PATH       PEM CA path, required for an mqtts:// URL
 *   HQ_SMART_HOME_HA_CLIENT_CERT   PEM client certificate (mutual TLS, optional)
 *   HQ_SMART_HOME_HA_CLIENT_KEY    PEM client key (mutual TLS, optional)
 *   HQ_SMART_HOME_HA_RUN_MS        exit after N ms (0 = run forever)
 *   HQ_SMART_HOME_HA_NETWORK_UP_MS simulated link-up delay (host build)
 *   HQ_SMART_HOME_HA_PUBLISH_MS    state publication period (default 5000)
 *
 * The three TLS knobs are empty by default, so the example keeps its plaintext
 * behaviour; setting an `mqtts://` broker URL without a CA is rejected by the
 * integration (an encrypted but unverified session is not a supported mode).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hq_config.h"

#include "cJSON.h"
#include "hq_app_state.h"
#include "smart_home_entities.h"
#include "hq_integration.h"
#include "osal_log.h"
#include "osal_ota.h"
#include "osal_task.h"

#if defined(CONFIG_HQ_STORAGE) && CONFIG_HQ_STORAGE
#include "osal_mount.h"
#endif

#if defined(CONFIG_HQ_MONGOOSE) && CONFIG_HQ_MONGOOSE
#include "mongoose_process.h"
#endif

#if defined(CONFIG_HQ_NET) && CONFIG_HQ_NET
#include "hq_net.h"
#endif

#if defined(CONFIG_HQ_NET_WIFI) && CONFIG_HQ_NET_WIFI
#include "hq_net_wifi.h"
#endif

#if defined(CONFIG_HQ_WIFI_PROVISIONING) && CONFIG_HQ_WIFI_PROVISIONING
#include "wifi_http_provisioning.h"
#endif

#if defined(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK) && \
	CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK
#include "wifi_provisioning_controller.h"
#endif

/* ------------------------------------------------------------------------- */
/* Example-only defaults                                                     */
/* ------------------------------------------------------------------------- */

#ifndef SMART_HOME_HA_BROKER_URL
#define SMART_HOME_HA_BROKER_URL "mqtt://127.0.0.1:1883"
#endif

#ifndef SMART_HOME_HA_NODE_ID
#define SMART_HOME_HA_NODE_ID "smart_home_ha"
#endif

#ifndef SMART_HOME_HA_DEVICE_NAME
#define SMART_HOME_HA_DEVICE_NAME "Smart Home HA"
#endif

#ifndef SMART_HOME_HA_SITE_ID
#define SMART_HOME_HA_SITE_ID "default"
#endif

/* TLS material of a verified session, empty by default: the example stays a
 * plaintext device unless the operator points it at a TLS broker and supplies
 * the certificate store paths. */
#ifndef SMART_HOME_HA_CA_PATH
#define SMART_HOME_HA_CA_PATH ""
#endif

#ifndef SMART_HOME_HA_CLIENT_CERT_PATH
#define SMART_HOME_HA_CLIENT_CERT_PATH ""
#endif

#ifndef SMART_HOME_HA_CLIENT_KEY_PATH
#define SMART_HOME_HA_CLIENT_KEY_PATH ""
#endif

/* Provisioning access-point identity of this example. A product MUST set its
 * own identity before the Wi-Fi manager starts; the platform ships no default
 * AP password in any public header. */
#ifndef SMART_HOME_HA_AP_NAME
#define SMART_HOME_HA_AP_NAME "SmartHomeHA"
#endif

#ifndef SMART_HOME_HA_AP_PASSWORD
#define SMART_HOME_HA_AP_PASSWORD "SmartHome123"
#endif

#define SMART_HOME_HA_LOOP_PERIOD_MS 50u
#define SMART_HOME_HA_WATCHDOG_TIMEOUT_MS 10000u
#define SMART_HOME_HA_DEFAULT_PUBLISH_MS 5000u
#define SMART_HOME_HA_STATE_DOCUMENT_MAX 256u

/** Brightness range of the lamp: the lamp's range, which is also
 * what the discovery document of the integration advertises. */
#define SMART_HOME_HA_BRIGHTNESS_MAX SMART_HOME_BRIGHTNESS_MAX
/** Brightness a fresh device starts with (and the one `set_light` restores). */
#define SMART_HOME_HA_DEFAULT_BRIGHTNESS 100

/* ------------------------------------------------------------------------- */
/* Runtime context                                                           */
/* ------------------------------------------------------------------------- */

typedef struct smart_home_ha_ctx {
	bool light_on;
	int light_brightness;
	bool became_online;
	bool publish_requested;
	uint32_t start_ms;
	uint32_t last_publish_ms;
	uint32_t run_ms;
	uint32_t network_up_ms;
	uint32_t publish_period_ms;
	char broker_url[128];
	char node_id[HQ_INTEGRATION_ID_MAX_LEN + 1u];
	char site_id[HQ_INTEGRATION_SITE_MAX_LEN + 1u];
	char ca_path[HQ_INTEGRATION_CERT_PATH_MAX_LEN + 1u];
	char client_cert_path[HQ_INTEGRATION_CERT_PATH_MAX_LEN + 1u];
	char client_key_path[HQ_INTEGRATION_CERT_PATH_MAX_LEN + 1u];
} smart_home_ha_ctx_t;

static smart_home_ha_ctx_t s_ctx;

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static const char *env_or(const char *name, const char *fallback)
{
	const char *value = getenv(name);

	return (value != NULL && value[0] != '\0') ? value : fallback;
}

static uint32_t env_u32(const char *name, uint32_t fallback)
{
	const char *value = getenv(name);
	char *end = NULL;
	unsigned long parsed;

	if (value == NULL || value[0] == '\0') {
		return fallback;
	}

	parsed = strtoul(value, &end, 10);
	if (end == value) {
		return fallback;
	}

	return (uint32_t)parsed;
}

static void copy_config_string(char *destination, size_t capacity,
			       const char *source)
{
	size_t length = strlen(source);

	if (length >= capacity) {
		length = capacity - 1u;
	}
	memcpy(destination, source, length);
	destination[length] = '\0';
}

/* ------------------------------------------------------------------------- */
/* State document and publication                                            */
/* ------------------------------------------------------------------------- */

static uint32_t smart_home_uptime_ms(void)
{
	return osal_task_get_time_ms() - s_ctx.start_ms;
}

/**
 * Publish the complete state document of the device.
 *
 * The document is the whole state: the integration publishes it on the state
 * topic, and the discovery documents of the integration read its members -
 * `light.on` and `light.brightness` for the dimmable light, `uptime_ms` for the
 * uptime sensor and `state` for the online binary sensor.
 */
static void smart_home_publish_state(const char *reason)
{
	char document[SMART_HOME_HA_STATE_DOCUMENT_MAX];
	hq_integration_result_t result;

	if (!hq_app_state_is_online()) {
		return;
	}

	(void)snprintf(document, sizeof(document),
		       "{\"light\":{\"on\":%s,\"brightness\":%d},"
		       "\"uptime_ms\":%u,\"state\":\"online\",\"reason\":\"%s\"}",
		       s_ctx.light_on ? "true" : "false",
		       s_ctx.light_brightness,
		       (unsigned)smart_home_uptime_ms(),
		       reason != NULL ? reason : "state");

	result = hq_integration_publish_state(document);
	if (result == HQ_INTEGRATION_OK) {
		printf("[smart-home-ha] published state (reason=%s, light=%s, "
		       "brightness=%d)\n",
		       reason != NULL ? reason : "state",
		       s_ctx.light_on ? "on" : "off", s_ctx.light_brightness);
	} else {
		printf("[smart-home-ha] state publication failed (reason=%s, "
		       "result=%d)\n",
		       reason != NULL ? reason : "state", (int)result);
	}
}

/* ------------------------------------------------------------------------- */
/* Commands                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * Read the state requested by a `set_light` command.
 *
 * Home Assistant sends Home Assistant's own "ON"/"OFF" payload on the command
 * topic of the light, which the integration delivers as the JSON object
 * {"payload": "ON"|"OFF"}. A client that publishes the JSON document directly
 * ({"on": true|false}) is accepted as well.
 */
static bool parse_light_command(const char *payload_json, bool *out_on)
{
	cJSON *root = cJSON_Parse(payload_json);
	cJSON *member;
	bool parsed = false;

	if (root == NULL) {
		return false;
	}

	member = cJSON_GetObjectItemCaseSensitive(root, "on");
	if (cJSON_IsBool(member)) {
		*out_on = cJSON_IsTrue(member) ? true : false;
		parsed = true;
	} else if (cJSON_IsNumber(member)) {
		*out_on = member->valuedouble != 0.0;
		parsed = true;
	}

	if (!parsed) {
		member = cJSON_GetObjectItemCaseSensitive(root, "payload");
		if (cJSON_IsString(member)) {
			*out_on = strcmp(member->valuestring, "ON") == 0 ||
				  strcmp(member->valuestring, "true") == 0 ||
				  strcmp(member->valuestring, "1") == 0;
			parsed = true;
		}
	}

	cJSON_Delete(root);
	return parsed;
}

/**
 * Read the brightness requested by a `set_brightness` command.
 *
 * The payload of `brightness_command_template` is {"brightness": N}, where N is
 * the device value Home Assistant computed from its own 0..255 brightness. The
 * result is reported separately from the parse so the caller can tell "no
 * number" (a malformed command) from "number outside the range" (a rejected
 * command): both answer with a reason, neither is clamped.
 */
typedef enum smart_home_brightness_parse {
	SMART_HOME_BRIGHTNESS_OK = 0,
	SMART_HOME_BRIGHTNESS_MISSING,
	SMART_HOME_BRIGHTNESS_OUT_OF_RANGE
} smart_home_brightness_parse_t;

static smart_home_brightness_parse_t
parse_brightness_command(const char *payload_json, int *out_brightness)
{
	cJSON *root = cJSON_Parse(payload_json);
	cJSON *member;
	double value;
	smart_home_brightness_parse_t parsed = SMART_HOME_BRIGHTNESS_MISSING;

	if (root == NULL) {
		return SMART_HOME_BRIGHTNESS_MISSING;
	}

	member = cJSON_GetObjectItemCaseSensitive(root, "brightness");
	if (cJSON_IsNumber(member)) {
		value = member->valuedouble;
		if (value < 0.0 || value > (double)SMART_HOME_HA_BRIGHTNESS_MAX) {
			parsed = SMART_HOME_BRIGHTNESS_OUT_OF_RANGE;
		} else {
			*out_brightness = (int)value;
			parsed = SMART_HOME_BRIGHTNESS_OK;
		}
	}

	cJSON_Delete(root);
	return parsed;
}

static hq_integration_command_result_t
smart_home_on_command(const hq_integration_command_t *command,
		      char *response_json, size_t response_size,
		      void *user_data)
{
	bool on = false;
	int brightness = 0;

	(void)user_data;

	if (command == NULL || command->name == NULL) {
		return HQ_INTEGRATION_COMMAND_UNHANDLED;
	}

	if (strcmp(command->name, "set_light") == 0) {
		if (!parse_light_command(command->payload_json, &on)) {
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"missing boolean 'on'\"}");
			return HQ_INTEGRATION_COMMAND_REJECTED;
		}

		s_ctx.light_on = on;
		/* Switching on a lamp that is at 0 restores the default
		 * brightness: a light that is "on" at 0 would look off, which is
		 * not a state Home Assistant can show. */
		if (on && s_ctx.light_brightness == 0) {
			s_ctx.light_brightness = SMART_HOME_HA_DEFAULT_BRIGHTNESS;
		}
		printf("[smart-home-ha] light %s (command, brightness=%d)\n",
		       on ? "on" : "off", s_ctx.light_brightness);
		(void)snprintf(response_json, response_size,
			       "{\"on\":%s,\"brightness\":%d}",
			       on ? "true" : "false", s_ctx.light_brightness);
		/* The callback runs in the transport context and must not call
		 * back into the integration API: the supervisor loop publishes
		 * the new state as soon as it sees the request. */
		s_ctx.publish_requested = true;
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	if (strcmp(command->name, "set_brightness") == 0) {
		switch (parse_brightness_command(command->payload_json,
						 &brightness)) {
		case SMART_HOME_BRIGHTNESS_MISSING:
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"missing 'brightness'\"}");
			return HQ_INTEGRATION_COMMAND_REJECTED;

		case SMART_HOME_BRIGHTNESS_OUT_OF_RANGE:
			/* The device owns the range of the lamp; the discovery
			 * document advertises it as `brightness_scale`, so a value
			 * outside it is a broken client, not a value to clamp. */
			(void)snprintf(response_json, response_size,
				       "{\"error\":\"brightness out of range\","
				       "\"min\":0,\"max\":%d}",
				       SMART_HOME_HA_BRIGHTNESS_MAX);
			return HQ_INTEGRATION_COMMAND_REJECTED;

		case SMART_HOME_BRIGHTNESS_OK:
			break;
		}

		s_ctx.light_brightness = brightness;
		/* A brightness of 0 is "off" in Home Assistant, any other value
		 * switches the lamp on (the documented effect of the command). */
		s_ctx.light_on = brightness > 0;
		printf("[smart-home-ha] brightness %d (command, light=%s)\n",
		       brightness, s_ctx.light_on ? "on" : "off");
		(void)snprintf(response_json, response_size,
			       "{\"brightness\":%d,\"on\":%s}", brightness,
			       s_ctx.light_on ? "true" : "false");
		s_ctx.publish_requested = true;
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	if (strcmp(command->name, "get_state") == 0) {
		(void)snprintf(response_json, response_size,
			       "{\"light\":{\"on\":%s,\"brightness\":%d},"
			       "\"uptime_ms\":%u,\"state\":\"%s\"}",
			       s_ctx.light_on ? "true" : "false",
			       s_ctx.light_brightness,
			       (unsigned)smart_home_uptime_ms(),
			       hq_app_state_is_online() ? "online" : "offline");
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	if (strcmp(command->name, "ping") == 0) {
		(void)snprintf(response_json, response_size, "{\"ok\":true}");
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	return HQ_INTEGRATION_COMMAND_UNHANDLED;
}

/* ------------------------------------------------------------------------- */
/* Application state machine callbacks                                       */
/* ------------------------------------------------------------------------- */

static void smart_home_on_state_enter(hq_app_state_t from, hq_app_state_t to,
				      hq_app_state_event_t event,
				      hq_app_transition_owner_t owner,
				      uint32_t session)
{
	(void)event;
	(void)owner;
	(void)session;

	printf("[smart-home-ha] state: %d -> %d\n", (int)from, (int)to);

	if (to == HQ_APP_STATE_ONLINE) {
		s_ctx.became_online = true;
	}
}

static void smart_home_on_safe_state(hq_app_state_t state,
				     hq_app_state_event_t event,
				     hq_app_transition_owner_t owner,
				     uint32_t session)
{
	(void)session;

	printf("[smart-home-ha] safe state: state=%d event=%d owner=%d\n",
	       (int)state, (int)event, (int)owner);
}

/* ------------------------------------------------------------------------- */
/* Boot helpers                                                              */
/* ------------------------------------------------------------------------- */

/* Filesystem stage: the ESP image mounts the littlefs storage partition that
 * backs saved Wi-Fi credentials; the host build has no persistent partition,
 * so the stage trivially succeeds. */
static bool smart_home_storage_bootstrap(void)
{
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP && \
	defined(CONFIG_HQ_STORAGE) && CONFIG_HQ_STORAGE
	if (osal_mount("storage", "/littlefs") == OSAL_SUCCESS) {
		return true;
	}

	printf("[smart-home-ha] storage mount failed; formatting the "
	       "partition\n");
	if (osal_mkfs(NULL, "storage", "/littlefs", 0U, 0U) != OSAL_SUCCESS) {
		return false;
	}

	return osal_mount("storage", "/littlefs") == OSAL_SUCCESS;
#else
	return true;
#endif
}

#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP && \
	defined(CONFIG_HQ_NET) && CONFIG_HQ_NET &&               \
	defined(CONFIG_HQ_NET_WIFI) && CONFIG_HQ_NET_WIFI
static void smart_home_net_on_connected(void *context)
{
	(void)context;
	printf("[smart-home-ha] network connected\n");
}

static void smart_home_net_on_disconnected(void *context)
{
	(void)context;
	printf("[smart-home-ha] network disconnected\n");
}
#endif

static bool smart_home_network_start(void)
{
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP && \
	defined(CONFIG_HQ_NET) && CONFIG_HQ_NET &&               \
	defined(CONFIG_HQ_NET_WIFI) && CONFIG_HQ_NET_WIFI
	hq_net_wifi_config_t wifi_config;
	hq_net_config_t net_config;
	hq_net_callbacks_t callbacks;

	memset(&wifi_config, 0, sizeof(wifi_config));
	wifi_config.startup_mode = HQ_NET_WIFI_STARTUP_MODE_PROVISIONING;
	wifi_config.provisioning_ap_name = SMART_HOME_HA_AP_NAME;
	wifi_config.provisioning_ap_password = SMART_HOME_HA_AP_PASSWORD;

	memset(&net_config, 0, sizeof(net_config));
	net_config.backend = HQ_NET_BACKEND_WIFI;
	net_config.backend_config = &wifi_config;

	memset(&callbacks, 0, sizeof(callbacks));
	callbacks.on_connected = smart_home_net_on_connected;
	callbacks.on_disconnected = smart_home_net_on_disconnected;

	if (hq_net_start(&net_config, &callbacks) != HQ_NET_OK) {
		printf("[smart-home-ha] Wi-Fi network start failed\n");
		return false;
	}

	return true;
#else
	return true;
#endif
}

/* Provisioning stage. Started after the network service opened the Wi-Fi link
 * and after the Mongoose process is running: the portal's HTTP/DNS listeners
 * are Mongoose connections. */
static bool smart_home_provisioning_start(void)
{
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP

#if defined(CONFIG_HQ_WIFI_PROVISIONING) && CONFIG_HQ_WIFI_PROVISIONING
	if (!wifi_http_provisioning_set_http_url(
		    CONFIG_HQ_WIFI_PROVISIONING_HTTP_URL) ||
	    !wifi_http_provisioning_set_dns_url(
		    CONFIG_HQ_WIFI_PROVISIONING_DNS_URL)) {
		printf("[smart-home-ha] provisioning listener configuration "
		       "failed\n");
		return false;
	}
#endif

#if defined(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK) && \
	CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK
	if (!wifi_provisioning_controller_init()) {
		printf("[smart-home-ha] provisioning fallback controller "
		       "failed\n");
		return false;
	}
	printf("[smart-home-ha] provisioning controller state=%d\n",
	       (int)wifi_provisioning_controller_get_state());
#endif

#endif /* ESP */

	return true;
}

static bool smart_home_link_is_up(uint32_t elapsed_ms, uint32_t simulated_up_ms)
{
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP
	(void)elapsed_ms;
	(void)simulated_up_ms;
	return hq_net_is_connected();
#else
	return elapsed_ms >= simulated_up_ms;
#endif
}

static bool smart_home_provisioning_active(void)
{
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP && \
	defined(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK) &&    \
	CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK
	return wifi_provisioning_controller_get_state() ==
	       WIFI_PROVISIONING_CONTROLLER_PROVISIONING;
#else
	return false;
#endif
}

static bool smart_home_provisioning_finished(void)
{
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP && \
	defined(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK) &&    \
	CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK
	/* Leaving PROVISIONING through GRACE / RETIRING_AP / ONLINE means the
	 * portal saved a working credential; AWAITING_CONNECT means the
	 * controller returned to the normal saved-credential path. */
	wifi_provisioning_controller_state_t state =
		wifi_provisioning_controller_get_state();

	return state != WIFI_PROVISIONING_CONTROLLER_PROVISIONING;
#else
	return true;
#endif
}

/* ------------------------------------------------------------------------- */
/* Integration                                                               */
/* ------------------------------------------------------------------------- */

static bool smart_home_integration_start(void)
{
	hq_integration_config_t config;
	hq_integration_result_t result;

	memset(&config, 0, sizeof(config));
	config.endpoint = s_ctx.broker_url;
	config.integration_id = s_ctx.node_id;
	config.credential = NULL;
	config.device_name = SMART_HOME_HA_DEVICE_NAME;
	config.site_id = s_ctx.site_id;
	config.keepalive_sec = 30;
	config.entities = smart_home_entities;
	config.entity_count = SMART_HOME_ENTITY_COUNT;
	/* Empty unless the runtime knobs supply them: a plaintext profile passes
	 * no TLS material at all, a TLS one passes its certificate store paths. */
	config.ca_path = s_ctx.ca_path;
	config.client_cert_path = s_ctx.client_cert_path;
	config.client_key_path = s_ctx.client_key_path;

	result = hq_integration_init(&config);
	if (result != HQ_INTEGRATION_OK) {
		printf("[smart-home-ha] integration init failed (result=%d)\n",
		       (int)result);
		return false;
	}

	result = hq_integration_on_command(smart_home_on_command, NULL);
	if (result != HQ_INTEGRATION_OK &&
	    result != HQ_INTEGRATION_ERR_TRANSPORT) {
		printf("[smart-home-ha] command subscription failed "
		       "(result=%d)\n",
		       (int)result);
		return false;
	}

	printf("[smart-home-ha] integration ready (endpoint=%s, node=%s, "
	       "site=%s)\n",
	       s_ctx.broker_url, s_ctx.node_id, s_ctx.site_id);
	return true;
}

static bool smart_home_integration_ready(void)
{
	hq_integration_status_t status;

	if (hq_integration_status(&status) != HQ_INTEGRATION_OK) {
		return false;
	}

	return status.connection == HQ_INTEGRATION_CONNECTION_READY;
}

/* ------------------------------------------------------------------------- */
/* Gate progression (single supervisor loop, single watchdog owner)          */
/* ------------------------------------------------------------------------- */

static void smart_home_deliver(hq_app_state_event_t event,
			       hq_app_transition_owner_t owner,
			       const char *what)
{
	hq_app_state_status_t status = hq_app_state_deliver(event, owner);

	if (status != HQ_APP_STATE_OK) {
		printf("[smart-home-ha] event %s rejected (status=%d)\n", what,
		       (int)status);
	}
}

static void smart_home_advance_gates(uint32_t elapsed_ms)
{
	hq_app_state_t state = hq_app_state_current();

#if HQ_APP_GATE_NETWORK_ENABLED
	if (state == HQ_APP_STATE_NETWORK) {
#if HQ_APP_GATE_PROVISIONING_ENABLED
		if (smart_home_provisioning_active()) {
			smart_home_deliver(HQ_APP_EVENT_PROVISIONING_STARTED,
					   HQ_APP_OWNER_NETWORK,
					   "PROVISIONING_STARTED");
			return;
		}
#endif
		if (smart_home_link_is_up(elapsed_ms, s_ctx.network_up_ms)) {
			smart_home_deliver(HQ_APP_EVENT_NETWORK_CONNECTED,
					   HQ_APP_OWNER_NETWORK,
					   "NETWORK_CONNECTED");
		}
		return;
	}
#else
	(void)elapsed_ms;
#endif

#if HQ_APP_GATE_PROVISIONING_ENABLED
	if (state == HQ_APP_STATE_PROVISIONING) {
		if (smart_home_provisioning_finished()) {
			smart_home_deliver(HQ_APP_EVENT_PROVISIONING_SUCCEEDED,
					   HQ_APP_OWNER_NETWORK,
					   "PROVISIONING_SUCCEEDED");
		}
		return;
	}
#endif

#if HQ_APP_GATE_TLS_ENABLED
	if (state == HQ_APP_STATE_TLS) {
		/* The integration reports READY once the broker session is up and
		 * its discovery documents have been published. */
		if (smart_home_integration_ready()) {
			smart_home_deliver(HQ_APP_EVENT_TLS_CONNECTED,
					   HQ_APP_OWNER_MQTT, "TLS_CONNECTED");
		}
		return;
	}
#endif

#if HQ_APP_GATE_SYNC_ENABLED
	if (state == HQ_APP_STATE_SYNC) {
		smart_home_deliver(HQ_APP_EVENT_SYNC_COMPLETE,
				   HQ_APP_OWNER_INTEGRATION, "SYNC_COMPLETE");
		return;
	}
#endif

#if !HQ_APP_GATE_NETWORK_ENABLED && HQ_APP_GATE_HEARTBEAT_ENABLED
	if (state == HQ_APP_STATE_HEARTBEAT) {
		smart_home_deliver(HQ_APP_EVENT_HEARTBEAT,
				   HQ_APP_OWNER_HEARTBEAT, "HEARTBEAT");
	}
#endif
}

/* ------------------------------------------------------------------------- */
/* Supervisor loop                                                           */
/* ------------------------------------------------------------------------- */

static int smart_home_run(void)
{
	hq_app_state_config_t state_config;
	uint32_t elapsed_ms;

	printf("\n=========================================================\n");
	printf("     smart_home_ha — MQTT / Home Assistant discovery\n");
	printf("=========================================================\n");
	printf("  broker : %s\n", s_ctx.broker_url);
	printf("  node   : %s (site %s)\n", s_ctx.node_id, s_ctx.site_id);
	printf("  tls    : %s\n",
	       s_ctx.ca_path[0] != '\0' ? s_ctx.ca_path : "none (plaintext)");
	printf("=========================================================\n\n");

	osal_ota_init();

	memset(&state_config, 0, sizeof(state_config));
	state_config.watchdog_timeout_ms = SMART_HOME_HA_WATCHDOG_TIMEOUT_MS;
	state_config.on_state_enter = smart_home_on_state_enter;
	state_config.on_safe_state = smart_home_on_safe_state;

	if (hq_app_state_init(&state_config) != HQ_APP_STATE_OK ||
	    hq_app_state_start() != HQ_APP_STATE_OK) {
		printf("[smart-home-ha] application state machine start "
		       "failed\n");
		return 1;
	}

	if (!smart_home_storage_bootstrap()) {
		smart_home_deliver(HQ_APP_EVENT_FS_FAIL, HQ_APP_OWNER_FILESYSTEM,
				   "FS_FAIL");
		return 1;
	}
	smart_home_deliver(HQ_APP_EVENT_FS_OK, HQ_APP_OWNER_FILESYSTEM,
			   "FS_OK");
	smart_home_deliver(HQ_APP_EVENT_CONFIG_OK, HQ_APP_OWNER_CONFIGURATION,
			   "CONFIG_OK");

	if (!smart_home_network_start()) {
		smart_home_deliver(HQ_APP_EVENT_NETWORK_FAILED,
				   HQ_APP_OWNER_NETWORK, "NETWORK_FAILED");
		return 1;
	}

	/* The Mongoose process (HTTP/DNS engine and the MQTT backend event loop)
	 * needs the platform network stack, so it starts only after the Wi-Fi
	 * link is up; the provisioning portal and the MQTT client come after
	 * it. */
#if defined(CONFIG_HQ_MONGOOSE) && CONFIG_HQ_MONGOOSE
	MongooseProcess_Init();
#endif

	if (!smart_home_provisioning_start()) {
		return 1;
	}

	if (!smart_home_integration_start()) {
		return 1;
	}

	s_ctx.start_ms = osal_task_get_time_ms();
	s_ctx.last_publish_ms = s_ctx.start_ms;

	for (;;) {
		uint32_t now = osal_task_get_time_ms();

		elapsed_ms = now - s_ctx.start_ms;

		/* The single watchdog feed point and the retry schedule. */
		(void)hq_app_state_poll();

		smart_home_advance_gates(elapsed_ms);

		if (s_ctx.became_online) {
			s_ctx.became_online = false;
			/* A freshly updated image is confirmed only after the
			 * application reached ONLINE, which is what makes the
			 * bootloader rollback safe. */
			if (osal_ota_needs_confirmation()) {
				(void)osal_ota_confirm_running_image();
				printf("[smart-home-ha] running image "
				       "confirmed\n");
			}
			smart_home_publish_state("online");
			s_ctx.last_publish_ms = now;
		}

		if (hq_app_state_is_online() &&
		    (s_ctx.publish_requested ||
		     (now - s_ctx.last_publish_ms) >= s_ctx.publish_period_ms)) {
			const char *reason =
				s_ctx.publish_requested ? "command" : "timer";

			s_ctx.publish_requested = false;
			s_ctx.last_publish_ms = now;
			smart_home_publish_state(reason);
		}

		if (s_ctx.run_ms != 0u && elapsed_ms >= s_ctx.run_ms) {
			break;
		}

		(void)osal_task_delay_ms(SMART_HOME_HA_LOOP_PERIOD_MS);
	}

	printf("[smart-home-ha] shutting down\n");
	hq_integration_deinit();

#if defined(CONFIG_HQ_NET) && CONFIG_HQ_NET && \
	defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP
#if defined(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK) && \
	CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK
	wifi_provisioning_controller_deinit();
#endif
	hq_net_stop();
#endif

	hq_app_state_deinit();

#if defined(CONFIG_HQ_MONGOOSE) && CONFIG_HQ_MONGOOSE
	MongooseProcess_Deinit();
#endif

	return 0;
}

/* ------------------------------------------------------------------------- */
/* Entry point                                                               */
/* ------------------------------------------------------------------------- */

static void smart_home_load_configuration(void)
{
	const char *broker =
		env_or("HQ_SMART_HOME_HA_BROKER_URL", SMART_HOME_HA_BROKER_URL);
	const char *node =
		env_or("HQ_SMART_HOME_HA_NODE_ID", SMART_HOME_HA_NODE_ID);
	const char *site =
		env_or("HQ_SMART_HOME_HA_SITE_ID", SMART_HOME_HA_SITE_ID);

	copy_config_string(s_ctx.broker_url, sizeof(s_ctx.broker_url), broker);
	copy_config_string(s_ctx.node_id, sizeof(s_ctx.node_id), node);
	copy_config_string(s_ctx.site_id, sizeof(s_ctx.site_id), site);
	copy_config_string(s_ctx.ca_path, sizeof(s_ctx.ca_path),
			   env_or("HQ_SMART_HOME_HA_CA_PATH",
				  SMART_HOME_HA_CA_PATH));
	copy_config_string(s_ctx.client_cert_path,
			   sizeof(s_ctx.client_cert_path),
			   env_or("HQ_SMART_HOME_HA_CLIENT_CERT",
				  SMART_HOME_HA_CLIENT_CERT_PATH));
	copy_config_string(s_ctx.client_key_path, sizeof(s_ctx.client_key_path),
			   env_or("HQ_SMART_HOME_HA_CLIENT_KEY",
				  SMART_HOME_HA_CLIENT_KEY_PATH));

	s_ctx.run_ms = env_u32("HQ_SMART_HOME_HA_RUN_MS", 0u);
	s_ctx.network_up_ms = env_u32("HQ_SMART_HOME_HA_NETWORK_UP_MS", 250u);
	s_ctx.publish_period_ms = env_u32("HQ_SMART_HOME_HA_PUBLISH_MS",
					  SMART_HOME_HA_DEFAULT_PUBLISH_MS);
	s_ctx.light_on = false;
	s_ctx.light_brightness = SMART_HOME_HA_DEFAULT_BRIGHTNESS;
}

#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP

void app_main(void)
{
	smart_home_load_configuration();
	(void)smart_home_run();
}

#else

int main(void)
{
	smart_home_load_configuration();
	return smart_home_run();
}

#endif
