/*
 * hq_net Ethernet backend (stub).
 *
 * The backend interface and its Kconfig gate (HQ_NET_ETH, ESP platforms only)
 * are in place; the ESP-IDF esp_eth implementation follows when Ethernet
 * hardware is part of a product. Until then the backend reports that the link
 * cannot be brought up instead of silently accepting a start request.
 */

#include "hq_net_backend.h"

#include <stdbool.h>

#include "osal_log.h"

static int eth_backend_start(const void *config,
			     hq_net_backend_event_cb_t on_event,
			     void *context)
{
	(void)config;
	(void)on_event;
	(void)context;
	osal_log_error("[net] Ethernet backend is not implemented yet");
	return HQ_NET_ERR_START_FAILED;
}

static void eth_backend_stop(void)
{
}

static bool eth_backend_is_connected(void)
{
	return false;
}

static bool eth_backend_reconnect(void)
{
	return false;
}

static const hq_net_backend_ops_t s_eth_backend_ops = {
	.start = eth_backend_start,
	.stop = eth_backend_stop,
	.is_connected = eth_backend_is_connected,
	.reconnect = eth_backend_reconnect,
};

const hq_net_backend_ops_t *hq_net_eth_backend_ops(void)
{
	return &s_eth_backend_ops;
}
