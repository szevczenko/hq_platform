/*
 * smart_home_button — minimal smart-home (Wi-Fi) example.
 *
 * The example is the reference image of the `smart_home_wifi` profile
 * (defconfig/smart_home_wifi.defconfig) and demonstrates the complete
 * application-side chain of a Wi-Fi product:
 *
 *   - Wi-Fi management and HTTP provisioning (captive portal, automatic
 *     fallback when no saved credential exists),
 *   - the network service (hq_net) in front of the Wi-Fi component,
 *   - the MQTT client (hq_mqtt) and the ThingsBoard integration
 *     (hq_thingsboard) through the integration-neutral contract
 *     hq_integration.h,
 *   - the button input service (hq_input / hq_button),
 *   - the application state machine (hq_app_state) driven by the profile
 *     lifecycle gates: NETWORK, PROVISIONING, TLS, SYNC.
 *
 * Boot sequence and gates
 * -----------------------
 *   1. the supervisor starts the state machine (BOOT -> FILESYSTEM),
 *   2. the filesystem/storage bootstrap result is delivered (FS_OK),
 *   3. the product configuration is validated (CONFIG_OK),
 *   4. the network stage waits for the Wi-Fi link; while no usable credential
 *      exists the provisioning gate keeps the device in PROVISIONING
 *      (output off) until the portal saved a credential,
 *   5. the TLS gate waits for a ready broker session,
 *   6. the SYNC gate waits for the integration to be ready for state
 *      publication, then the device is ONLINE.
 *
 * Every gate is advanced by polling from the single supervisor loop, which is
 * also the only caller of hq_app_state_poll() (the documented watchdog owner).
 * A gate the profile disables simply disappears from the sequence.
 *
 * Button state publication
 * ------------------------
 * The button state is published as the device state document through
 * hq_integration_publish_state() once the device is ONLINE, and again on every
 * button event (pressed / released / long press). ThingsBoard maps that
 * document to device telemetry (v1/devices/me/telemetry). Publication while a
 * gate is closed is ignored (the state machine is not ONLINE yet): the
 * example never reports state before the lifecycle allows it.
 *
 * Host (POSIX) build
 * ------------------
 * A POSIX host has neither Wi-Fi hardware nor a provisioning portal, so the
 * network and provisioning gates are simulated with a deterministic link-up
 * delay, while the MQTT client connects to a real broker (default
 * mqtt://127.0.0.1:1883, overridable with HQ_SMART_HOME_BROKER_URL). The
 * button is wired to the simulated POSIX GPIO backend: the host-only
 * simulation re-initializes the input pin with a different pull, which is
 * exactly the electrical level change a real button produces, and the real
 * hq_button debounce/long-press logic runs on top of it.
 *
 * Runtime knobs (POSIX test harness; the defaults fit the ESP build)
 * ------------------------------------------------------------------
 *   HQ_SMART_HOME_BROKER_URL     broker URL (default mqtt://127.0.0.1:1883)
 *   HQ_SMART_HOME_ACCESS_TOKEN   ThingsBoard access token / MQTT user name
 *   HQ_SMART_HOME_RUN_MS         exit after N ms (0 = run forever, the default)
 *   HQ_SMART_HOME_NETWORK_UP_MS  simulated link-up delay (host build)
 *   HQ_SMART_HOME_PRESS_AFTER_MS simulated first button press (0 = never)
 *
 * OTA
 * ---
 * osal_ota_init() runs during boot so a freshly updated image can be
 * confirmed once the application is ONLINE (the bootloader rollback is enabled
 * in the ESP configuration, see defconfig/smart_home_wifi.defconfig).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hq_config.h"

#include "hal_gpio.h"
#include "hq_app_state.h"
#include "hq_button.h"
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

#ifndef SMART_HOME_BUTTON_PIN
#define SMART_HOME_BUTTON_PIN 4u
#endif

#ifndef SMART_HOME_BROKER_URL
#define SMART_HOME_BROKER_URL "mqtt://127.0.0.1:1883"
#endif

#ifndef SMART_HOME_ACCESS_TOKEN
#define SMART_HOME_ACCESS_TOKEN "smart_home_button_token"
#endif

#ifndef SMART_HOME_DEVICE_NAME
#define SMART_HOME_DEVICE_NAME "Smart Home Button"
#endif

/* Provisioning access-point identity of this example. A product MUST set its
 * own identity before the Wi-Fi manager starts; the platform ships no default
 * AP password in any public header. */
#ifndef SMART_HOME_AP_NAME
#define SMART_HOME_AP_NAME "SmartHomeButton"
#endif

#ifndef SMART_HOME_AP_PASSWORD
#define SMART_HOME_AP_PASSWORD "SmartHome123"
#endif

#define SMART_HOME_BUTTON_DEBOUNCE_MS 50u
#define SMART_HOME_BUTTON_LONG_PRESS_MS 2000u
#define SMART_HOME_LOOP_PERIOD_MS 50u
#define SMART_HOME_WATCHDOG_TIMEOUT_MS 10000u
#define SMART_HOME_SIM_RELEASE_DELAY_MS 300u

/* ------------------------------------------------------------------------- */
/* Runtime context                                                           */
/* ------------------------------------------------------------------------- */

typedef struct smart_home_ctx {
	hq_button_t button;
	bool online;
	bool became_online;
	bool sim_button_pressed;
	uint32_t press_count;
	uint32_t start_ms;
	const char *last_event;
	char broker_url[128];
	char access_token[128];
	uint32_t run_ms;
	uint32_t network_up_ms;
	uint32_t press_after_ms;
} smart_home_ctx_t;

static smart_home_ctx_t s_ctx;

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

static void smart_home_publish_state(const char *reason)
{
	char document[256];
	hq_integration_result_t result;

	if (!hq_app_state_is_online()) {
		return;
	}

	(void)snprintf(document, sizeof(document),
		       "{\"button\":{\"pressed\":%s,\"press_count\":%u,"
		       "\"last_event\":\"%s\"},\"uptime_ms\":%u,"
		       "\"state\":\"online\",\"reason\":\"%s\"}",
		       s_ctx.button.pressed ? "true" : "false",
		       (unsigned)s_ctx.press_count,
		       s_ctx.last_event != NULL ? s_ctx.last_event : "none",
		       (unsigned)(osal_task_get_time_ms() - s_ctx.start_ms),
		       reason != NULL ? reason : "state");

	result = hq_integration_publish_state(document);
	if (result == HQ_INTEGRATION_OK) {
		printf("[smart-home] published button state (reason=%s, "
		       "pressed=%s, press_count=%u)\n",
		       reason != NULL ? reason : "state",
		       s_ctx.button.pressed ? "true" : "false",
		       (unsigned)s_ctx.press_count);
	} else {
		printf("[smart-home] state publication failed (reason=%s, "
		       "result=%d)\n",
		       reason != NULL ? reason : "state", (int)result);
	}
}

/* ------------------------------------------------------------------------- */
/* Button                                                                    */
/* ------------------------------------------------------------------------- */

static void smart_home_on_button_event(hq_button_event_t event, void *context)
{
	smart_home_ctx_t *ctx = context;

	switch (event) {
	case HQ_BUTTON_EVENT_PRESSED:
		ctx->press_count++;
		ctx->last_event = "pressed";
		break;
	case HQ_BUTTON_EVENT_RELEASED:
		ctx->last_event = "released";
		break;
	case HQ_BUTTON_EVENT_LONG_PRESS:
		ctx->last_event = "long_press";
		break;
	default:
		ctx->last_event = "unknown";
		break;
	}

	printf("[smart-home] button event: %s (press_count=%u)\n",
	       ctx->last_event, (unsigned)ctx->press_count);

	smart_home_publish_state(ctx->last_event);
}

#if !defined(CONFIG_HQ_PLATFORM_ESP) || !CONFIG_HQ_PLATFORM_ESP
/* Host-only: change the simulated electrical level of the button input.
 *
 * The POSIX HAL samples the level of an input pin from its pull
 * configuration, so re-initializing the pin with the opposite pull is exactly
 * the level change a real button produces. hq_button still owns the debounce
 * and long-press logic. */
static void smart_home_sim_button_level(bool pressed)
{
	hal_gpio_config_t config;

	memset(&config, 0, sizeof(config));
	config.pin = (hal_pin_t)SMART_HOME_BUTTON_PIN;
	config.output = false;
	config.polarity = HAL_POLARITY_ACTIVE_LOW;
	config.pull = pressed ? HAL_GPIO_PULL_DOWN : HAL_GPIO_PULL_UP;

	(void)hal_gpio_deinit((hal_pin_t)SMART_HOME_BUTTON_PIN);
	(void)hal_gpio_init(&config);
}

static void smart_home_sim_button(uint32_t elapsed_ms)
{
	bool pressed;
	uint32_t release_after_ms;

	if (s_ctx.press_after_ms == 0u) {
		return;
	}

	release_after_ms =
		s_ctx.press_after_ms + SMART_HOME_SIM_RELEASE_DELAY_MS;
	pressed = elapsed_ms >= s_ctx.press_after_ms &&
		  elapsed_ms < release_after_ms;

	if (pressed != s_ctx.sim_button_pressed) {
		s_ctx.sim_button_pressed = pressed;
		smart_home_sim_button_level(pressed);
		printf("[smart-home] simulated button %s\n",
		       pressed ? "press" : "release");
	}
}
#else
static void smart_home_sim_button(uint32_t elapsed_ms)
{
	(void)elapsed_ms;
}
#endif /* POSIX simulated button */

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

	printf("[smart-home] state: %d -> %d\n", (int)from, (int)to);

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

	printf("[smart-home] safe state: state=%d event=%d owner=%d\n",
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

	printf("[smart-home] storage mount failed; formatting the partition\n");
	if (osal_mkfs(NULL, "storage", "/littlefs", 0U, 0U) != OSAL_SUCCESS) {
		return false;
	}

	return osal_mount("storage", "/littlefs") == OSAL_SUCCESS;
#else
	return true;
#endif
}

/* Network stage: bring up the Wi-Fi link through the network service and, when
 * the profile enables the automatic fallback controller, let it open the
 * provisioning portal when no usable credential exists. The host build has no
 * Wi-Fi stack: the gate is simulated by smart_home_link_is_up(). */
#if defined(CONFIG_HQ_PLATFORM_ESP) && CONFIG_HQ_PLATFORM_ESP && \
	defined(CONFIG_HQ_NET) && CONFIG_HQ_NET &&               \
	defined(CONFIG_HQ_NET_WIFI) && CONFIG_HQ_NET_WIFI
static void smart_home_net_on_connected(void *context)
{
	(void)context;
	printf("[smart-home] network connected\n");
}

static void smart_home_net_on_disconnected(void *context)
{
	(void)context;
	printf("[smart-home] network disconnected\n");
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
	wifi_config.provisioning_ap_name = SMART_HOME_AP_NAME;
	wifi_config.provisioning_ap_password = SMART_HOME_AP_PASSWORD;

	memset(&net_config, 0, sizeof(net_config));
	net_config.backend = HQ_NET_BACKEND_WIFI;
	net_config.backend_config = &wifi_config;

	memset(&callbacks, 0, sizeof(callbacks));
	callbacks.on_connected = smart_home_net_on_connected;
	callbacks.on_disconnected = smart_home_net_on_disconnected;

	if (hq_net_start(&net_config, &callbacks) != HQ_NET_OK) {
		printf("[smart-home] Wi-Fi network start failed\n");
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
		printf("[smart-home] provisioning listener configuration failed\n");
		return false;
	}
#endif

#if defined(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK) && \
	CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK
	if (!wifi_provisioning_controller_init()) {
		printf("[smart-home] provisioning fallback controller failed\n");
		return false;
	}
	printf("[smart-home] provisioning controller state=%d\n",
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

static hq_integration_command_result_t
smart_home_on_command(const hq_integration_command_t *command,
		      char *response_json, size_t response_size,
		      void *user_data)
{
	(void)user_data;

	if (command == NULL || command->name == NULL) {
		return HQ_INTEGRATION_COMMAND_UNHANDLED;
	}

	if (strcmp(command->name, "get_state") == 0) {
		(void)snprintf(response_json, response_size,
			       "{\"pressed\":%s,\"press_count\":%u,"
			       "\"online\":%s}",
			       s_ctx.button.pressed ? "true" : "false",
			       (unsigned)s_ctx.press_count,
			       hq_app_state_is_online() ? "true" : "false");
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	if (strcmp(command->name, "ping") == 0) {
		(void)snprintf(response_json, response_size, "{\"ok\":true}");
		return HQ_INTEGRATION_COMMAND_ACCEPTED;
	}

	return HQ_INTEGRATION_COMMAND_UNHANDLED;
}

static bool smart_home_integration_start(void)
{
	hq_integration_config_t config;
	hq_integration_result_t result;

	memset(&config, 0, sizeof(config));
	config.endpoint = s_ctx.broker_url;
	config.integration_id = s_ctx.access_token;
	config.credential = s_ctx.access_token;
	config.device_name = SMART_HOME_DEVICE_NAME;
	config.keepalive_sec = 30;

	result = hq_integration_init(&config);
	if (result != HQ_INTEGRATION_OK) {
		printf("[smart-home] integration init failed (result=%d)\n",
		       (int)result);
		return false;
	}

	result = hq_integration_on_command(smart_home_on_command, NULL);
	if (result != HQ_INTEGRATION_OK &&
	    result != HQ_INTEGRATION_ERR_TRANSPORT) {
		printf("[smart-home] command subscription failed (result=%d)\n",
		       (int)result);
		return false;
	}

	printf("[smart-home] integration ready (endpoint=%s, id=%s)\n",
	       s_ctx.broker_url, s_ctx.access_token);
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
		printf("[smart-home] event %s rejected (status=%d)\n", what,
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
		if (smart_home_integration_ready()) {
			smart_home_deliver(HQ_APP_EVENT_TLS_CONNECTED,
					   HQ_APP_OWNER_MQTT, "TLS_CONNECTED");
		}
		return;
	}
#endif

#if HQ_APP_GATE_SYNC_ENABLED
	if (state == HQ_APP_STATE_SYNC) {
		/* The integration publishes its first complete state document
		 * below, once the machine is ONLINE, so the desired state is
		 * ready at this point. */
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
	hq_button_config_t button_config;
	uint32_t elapsed_ms;

	printf("\n=========================================================\n");
	printf("     smart_home_button — Wi-Fi / MQTT / ThingsBoard\n");
	printf("=========================================================\n");
	printf("  broker : %s\n", s_ctx.broker_url);
	printf("  token  : %s\n", s_ctx.access_token);
	printf("  button : GPIO %u (active low)\n",
	       (unsigned)SMART_HOME_BUTTON_PIN);
	printf("=========================================================\n\n");

	osal_ota_init();

	memset(&state_config, 0, sizeof(state_config));
	state_config.watchdog_timeout_ms = SMART_HOME_WATCHDOG_TIMEOUT_MS;
	state_config.on_state_enter = smart_home_on_state_enter;
	state_config.on_safe_state = smart_home_on_safe_state;

	if (hq_app_state_init(&state_config) != HQ_APP_STATE_OK ||
	    hq_app_state_start() != HQ_APP_STATE_OK) {
		printf("[smart-home] application state machine start failed\n");
		return 1;
	}

	if (!smart_home_storage_bootstrap()) {
		smart_home_deliver(HQ_APP_EVENT_FS_FAIL,
				   HQ_APP_OWNER_FILESYSTEM, "FS_FAIL");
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
	 * link is up; the provisioning portal and the MQTT client come after it. */
#if defined(CONFIG_HQ_MONGOOSE) && CONFIG_HQ_MONGOOSE
	MongooseProcess_Init();
#endif

	if (!smart_home_provisioning_start()) {
		return 1;
	}

	if (!smart_home_integration_start()) {
		return 1;
	}

	memset(&button_config, 0, sizeof(button_config));
	button_config.pin = (hal_pin_t)SMART_HOME_BUTTON_PIN;
	button_config.polarity = HAL_POLARITY_ACTIVE_LOW;
	button_config.debounce_ms = SMART_HOME_BUTTON_DEBOUNCE_MS;
	button_config.long_press_ms = SMART_HOME_BUTTON_LONG_PRESS_MS;
	button_config.on_event = smart_home_on_button_event;
	button_config.context = &s_ctx;

	if (hq_button_init(&s_ctx.button, &button_config) != HAL_OK) {
		printf("[smart-home] button init failed\n");
		return 1;
	}

	s_ctx.start_ms = osal_task_get_time_ms();

	for (;;) {
		uint32_t now = osal_task_get_time_ms();

		elapsed_ms = now - s_ctx.start_ms;

		/* The single watchdog feed point and the retry schedule. */
		(void)hq_app_state_poll();

		smart_home_advance_gates(elapsed_ms);

		if (s_ctx.became_online) {
			s_ctx.became_online = false;
			s_ctx.online = true;
			/* A freshly updated image is confirmed only after the
			 * application reached ONLINE, which is what makes the
			 * bootloader rollback safe. */
			if (osal_ota_needs_confirmation()) {
				(void)osal_ota_confirm_running_image();
				printf("[smart-home] running image confirmed\n");
			}
			smart_home_publish_state("online");
		}

		smart_home_sim_button(elapsed_ms);
		hq_button_poll(&s_ctx.button, now);

		if (s_ctx.run_ms != 0u && elapsed_ms >= s_ctx.run_ms) {
			break;
		}

		(void)osal_task_delay_ms(SMART_HOME_LOOP_PERIOD_MS);
	}

	printf("[smart-home] shutting down\n");
	hq_button_deinit(&s_ctx.button);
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
		env_or("HQ_SMART_HOME_BROKER_URL", SMART_HOME_BROKER_URL);
	const char *token =
		env_or("HQ_SMART_HOME_ACCESS_TOKEN", SMART_HOME_ACCESS_TOKEN);

	copy_config_string(s_ctx.broker_url, sizeof(s_ctx.broker_url), broker);
	copy_config_string(s_ctx.access_token, sizeof(s_ctx.access_token),
			   token);

	s_ctx.run_ms = env_u32("HQ_SMART_HOME_RUN_MS", 0u);
	s_ctx.network_up_ms = env_u32("HQ_SMART_HOME_NETWORK_UP_MS", 250u);
	s_ctx.press_after_ms = env_u32("HQ_SMART_HOME_PRESS_AFTER_MS", 0u);
	s_ctx.last_event = "none";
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
