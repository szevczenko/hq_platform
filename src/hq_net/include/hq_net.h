#ifndef HQ_NET_H
#define HQ_NET_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_NET_START_TIMEOUT_MS 10000u
#define HQ_NET_WAIT_POLL_INTERVAL_MS 50u

/** Transport backends the network service can be built on. */
typedef enum hq_net_backend {
	/** Wi-Fi link, provided by the Wi-Fi management component. */
	HQ_NET_BACKEND_WIFI = 0,
	/** Ethernet link, provided by a platform Ethernet backend. */
	HQ_NET_BACKEND_ETH = 1
} hq_net_backend_t;

/**
 * Backend and startup policy. The struct carries no backend-specific types:
 * backend_config points at the configuration structure of the selected
 * backend (for the Wi-Fi backend hq_net_wifi_config_t from
 * "hq_net_wifi.h") and is only read during hq_net_start().
 */
typedef struct hq_net_config {
	hq_net_backend_t backend;
	const void *backend_config;
} hq_net_config_t;

/**
 * Event callbacks are copied by value. The context must remain valid through
 * hq_net_stop(); callbacks run synchronously in the backend event task, and
 * lifecycle calls must not be made from a callback. A disconnect invokes
 * before_disconnected before on_disconnected while the event is current.
 * Callbacks are invoked with the hq_net lock held, so a stop cannot race a
 * delivery; keep them short and non-blocking.
 */
typedef struct hq_net_callbacks {
	void (*on_connected)(void *context);
	void (*before_disconnected)(void *context);
	void (*on_disconnected)(void *context);
	void *context;
} hq_net_callbacks_t;

typedef enum hq_net_status {
	HQ_NET_OK = 0,
	HQ_NET_ERR_INVALID_ARGUMENT = -1,
	HQ_NET_ERR_ALREADY_STARTED = -2,
	HQ_NET_ERR_START_FAILED = -3
} hq_net_status_t;

/** Start and synchronously wait for backend readiness before returning. */
int hq_net_start(const hq_net_config_t *config,
		 const hq_net_callbacks_t *callbacks);
/** Disarm callbacks, unsubscribe, and request backend disconnect. */
void hq_net_stop(void);
bool hq_net_is_connected(void);
bool hq_net_wait_connected(uint32_t timeout_ms);
int hq_net_reconnect(void);

#ifdef __cplusplus
}
#endif

#endif