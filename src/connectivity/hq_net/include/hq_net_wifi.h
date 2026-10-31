#ifndef HQ_NET_WIFI_H
#define HQ_NET_WIFI_H

#include <stdbool.h>
#include <stdint.h>

#include "hq_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Startup behavior of the Wi-Fi network backend. */
typedef enum hq_net_wifi_startup_mode {
	/** Fresh devices start AP+station; saved credentials use station. */
	HQ_NET_WIFI_STARTUP_MODE_PROVISIONING = 0,
	/** Always start the station interface only. */
	HQ_NET_WIFI_STARTUP_MODE_STATION_ONLY = 1
} hq_net_wifi_startup_mode_t;

/**
 * Wi-Fi backend configuration, passed through hq_net_config_t.backend_config
 * when hq_net_config_t.backend is HQ_NET_BACKEND_WIFI.
 */
typedef struct hq_net_wifi_config {
	hq_net_wifi_startup_mode_t startup_mode;
	/** Required for provisioning mode; the password must be non-empty. */
	const char *provisioning_ap_name;
	const char *provisioning_ap_password;
} hq_net_wifi_config_t;

/** Current RSSI of the connected Wi-Fi link, in dBm. */
bool hq_net_wifi_get_rssi(int *rssi_dbm);
/* RSSI maps linearly from -100 dBm (0%) to -50 dBm (100%), clamped. */
bool hq_net_wifi_get_link_quality(uint8_t *quality_percent, int *rssi_dbm);
/** Erase persisted Wi-Fi credentials without exposing their contents. */
bool hq_net_wifi_forget_credentials(void);

#ifdef __cplusplus
}
#endif

#endif
