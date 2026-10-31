#ifndef HQ_NET_BACKEND_H
#define HQ_NET_BACKEND_H

#include <stdbool.h>

#include "hq_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Private contract between the network service (hq_net.c) and the selected
 * link backend. The public hq_net.h API is backend independent; only the
 * backend sources include this header and the backend-specific public
 * headers (for example hq_net_wifi.h).
 */

/** Link event delivered by a backend to the network service. */
typedef void (*hq_net_backend_event_cb_t)(bool connected, void *context);

typedef struct hq_net_backend_ops {
	/**
	 * Bring the link up and synchronously wait for readiness. The backend
	 * validates its own configuration (HQ_NET_ERR_INVALID_ARGUMENT) and
	 * cleans up after a failure (HQ_NET_ERR_START_FAILED).
	 */
	int (*start)(const void *config, hq_net_backend_event_cb_t on_event,
		     void *context);
	/** Disarm events and stop or disconnect the link (idempotent). */
	void (*stop)(void);
	bool (*is_connected)(void);
	bool (*reconnect)(void);
} hq_net_backend_ops_t;

/** Backend operations, compiled only when the matching Kconfig backend is on. */
const hq_net_backend_ops_t *hq_net_wifi_backend_ops(void);
const hq_net_backend_ops_t *hq_net_eth_backend_ops(void);

#ifdef __cplusplus
}
#endif

#endif
