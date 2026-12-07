/*
 * hq_net Wi-Fi backend: adapts the Wi-Fi management component to the private
 * hq_net backend contract. Only this file sees wifi_managment.h; the public
 * hq_net API is backend independent.
 */

#include "hq_net_backend.h"

#include <stdbool.h>
#include <stdint.h>

#include "hq_net_wifi.h"
#include "osal_log.h"
#include "wifi_managment.h"

typedef struct hq_net_wifi_backend_state {
	hq_net_backend_event_cb_t on_event;
	void *context;
	bool subscribed;
} hq_net_wifi_backend_state_t;

static hq_net_wifi_backend_state_t s_wifi;

static void wifi_backend_event_cb(wifi_mgmt_event_t event, void *user_data)
{
	hq_net_wifi_backend_state_t *state = user_data;

	if (state == NULL || state->on_event == NULL) {
		return;
	}

	switch (event) {
	case WIFI_MGMT_EVENT_CONNECTED:
		state->on_event(true, state->context);
		break;
	case WIFI_MGMT_EVENT_DISCONNECTED:
	case WIFI_MGMT_EVENT_CONNECT_FAILED:
		state->on_event(false, state->context);
		break;
	default:
		break;
	}
}

static bool wifi_backend_subscribe(void)
{
	void *user_data = &s_wifi;
	return wifi_mgmt_subscribe(WIFI_MGMT_EVENT_CONNECTED,
				   wifi_backend_event_cb, user_data) &&
	       wifi_mgmt_subscribe(WIFI_MGMT_EVENT_DISCONNECTED,
				   wifi_backend_event_cb, user_data) &&
	       wifi_mgmt_subscribe(WIFI_MGMT_EVENT_CONNECT_FAILED,
				   wifi_backend_event_cb, user_data);
}

static void wifi_backend_unsubscribe(void)
{
	void *user_data = &s_wifi;
	(void)wifi_mgmt_unsubscribe(WIFI_MGMT_EVENT_CONNECTED,
				    wifi_backend_event_cb, user_data);
	(void)wifi_mgmt_unsubscribe(WIFI_MGMT_EVENT_DISCONNECTED,
				    wifi_backend_event_cb, user_data);
	(void)wifi_mgmt_unsubscribe(WIFI_MGMT_EVENT_CONNECT_FAILED,
				    wifi_backend_event_cb, user_data);
}

static void wifi_backend_reset_events(void)
{
	s_wifi.on_event = NULL;
	s_wifi.context = NULL;
	s_wifi.subscribed = false;
}

static int wifi_backend_start(const void *config,
			      hq_net_backend_event_cb_t on_event,
			      void *context)
{
	const hq_net_wifi_config_t *wifi_config = config;
	bool subscribed;
	bool ready;

	if (wifi_config == NULL || on_event == NULL ||
	    (wifi_config->startup_mode !=
		     HQ_NET_WIFI_STARTUP_MODE_PROVISIONING &&
	     wifi_config->startup_mode !=
		     HQ_NET_WIFI_STARTUP_MODE_STATION_ONLY) ||
	    (wifi_config->startup_mode ==
		     HQ_NET_WIFI_STARTUP_MODE_PROVISIONING &&
	     (wifi_config->provisioning_ap_name == NULL ||
	      wifi_config->provisioning_ap_password == NULL ||
	      wifi_config->provisioning_ap_name[0] == '\0' ||
	      wifi_config->provisioning_ap_password[0] == '\0'))) {
		return HQ_NET_ERR_INVALID_ARGUMENT;
	}

	s_wifi.on_event = on_event;
	s_wifi.context = context;

	wifi_mgmt_init();
	if (wifi_config->startup_mode == HQ_NET_WIFI_STARTUP_MODE_PROVISIONING &&
	    !wifi_mgmt_set_ap_credentials(wifi_config->provisioning_ap_name,
					  wifi_config->provisioning_ap_password)) {
		wifi_backend_reset_events();
		return HQ_NET_ERR_START_FAILED;
	}
	if (wifi_config->startup_mode == HQ_NET_WIFI_STARTUP_MODE_STATION_ONLY) {
		wifi_mgmt_set_wifi_type(T_WIFI_TYPE_CLIENT);
	} else {
		wifi_mgmt_set_wifi_type(wifi_mgmt_is_read_data() ?
						T_WIFI_TYPE_CLIENT :
						T_WIFI_TYPE_CLI_SER);
	}

	subscribed = wifi_backend_subscribe();
	s_wifi.subscribed = subscribed;
	wifi_mgmt_start();
	ready = subscribed && wifi_mgmt_wait_ready(HQ_NET_START_TIMEOUT_MS);

	if (!ready) {
		osal_log_error(
			"[net] Wi-Fi startup failed (subscribed=%d ready=%d)",
			(int)subscribed, (int)ready);
		wifi_backend_unsubscribe();
		(void)wifi_mgmt_stop();
		wifi_backend_reset_events();
		return HQ_NET_ERR_START_FAILED;
	}

	if (wifi_mgmt_is_read_data() && !wifi_mgmt_connect()) {
		osal_log_error("[net] Wi-Fi connect request rejected");
		if (s_wifi.on_event != NULL) {
			s_wifi.on_event(false, s_wifi.context);
		}
		wifi_backend_unsubscribe();
		(void)wifi_mgmt_stop();
		wifi_backend_reset_events();
		return HQ_NET_ERR_START_FAILED;
	}

	return HQ_NET_OK;
}

static void wifi_backend_stop(void)
{
	wifi_backend_unsubscribe();
	wifi_backend_reset_events();
	(void)wifi_mgmt_disconnect();
}

static bool wifi_backend_is_connected(void)
{
	return wifi_mgmt_is_connected();
}

static bool wifi_backend_reconnect(void)
{
	return wifi_mgmt_connect();
}

static const hq_net_backend_ops_t s_wifi_backend_ops = {
	.start = wifi_backend_start,
	.stop = wifi_backend_stop,
	.is_connected = wifi_backend_is_connected,
	.reconnect = wifi_backend_reconnect,
};

const hq_net_backend_ops_t *hq_net_wifi_backend_ops(void)
{
	return &s_wifi_backend_ops;
}

bool hq_net_wifi_get_rssi(int *rssi_dbm)
{
	if (rssi_dbm == NULL || !hq_net_is_connected()) {
		return false;
	}
	*rssi_dbm = wifi_mgmt_get_rssi();
	return true;
}

bool hq_net_wifi_get_link_quality(uint8_t *quality_percent, int *rssi_dbm)
{
	int rssi;
	if (quality_percent == NULL || !hq_net_wifi_get_rssi(&rssi)) {
		return false;
	}
	if (rssi <= -100) {
		*quality_percent = 0u;
	} else if (rssi >= -50) {
		*quality_percent = 100u;
	} else {
		*quality_percent = (uint8_t)((rssi + 100) * 2);
	}
	if (rssi_dbm != NULL) {
		*rssi_dbm = rssi;
	}
	return true;
}

bool hq_net_wifi_forget_credentials(void)
{
	return wifi_mgmt_erase_credentials();
}
