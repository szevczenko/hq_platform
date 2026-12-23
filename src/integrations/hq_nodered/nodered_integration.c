/**
 *******************************************************************************
 * @file    nodered_integration.c
 * @brief   Node-RED bridge (hq/v1 topic contract) implementation of
 *          hq_integration.h
 *
 * The component is the third implementation of the integration contract and
 * owns the hq/v1 topic namespace (meta, availability, state, event and command
 * topics under hq/v1/<site_id>/<device_id>/). It exists as a component so that
 * the HQ_INTEGRATION choice resolves to a real integration for a profile that
 * selects Node-RED: the image contains one implementation of the contract
 * instead of none.
 *
 * The transport is not part of the component yet. Every operation that needs
 * the broker session therefore answers HQ_INTEGRATION_ERR_UNSUPPORTED: the
 * topics, the will, the command subscription, the command results and the
 * heartbeat subscription are not implemented. The one exception is
 * hq_integration_status(), which never touches the transport and reports the
 * static snapshot an uninitialized integration has: OFFLINE, no handler, no
 * counters.
 *******************************************************************************
 */

#include "hq_integration.h"

#include <stddef.h>

hq_integration_result_t
hq_integration_init(const hq_integration_config_t *config)
{
	(void)config;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

void hq_integration_deinit(void)
{
	/* Nothing was opened by init(). */
}

hq_integration_result_t hq_integration_publish_state(const char *state_json)
{
	(void)state_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_command(hq_integration_command_fn_t handler, void *user_data)
{
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_publish_event(const char *entity,
						     const char *name,
						     const char *data_json)
{
	(void)entity;
	(void)name;
	(void)data_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_controller_heartbeat(hq_integration_heartbeat_fn_t handler,
				       void *user_data)
{
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_add_child(const hq_integration_child_t *child)
{
	(void)child;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_remove_child(const char *device_id)
{
	(void)device_id;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t hq_integration_set_child_online(const char *device_id,
							bool online)
{
	(void)device_id;
	(void)online;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_state(const char *device_id,
				   const char *state_json)
{
	(void)device_id;
	(void)state_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_publish_child_event(const char *device_id, const char *entity,
				   const char *name, const char *data_json)
{
	(void)device_id;
	(void)entity;
	(void)name;
	(void)data_json;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_on_child_command(hq_integration_child_command_fn_t handler,
				void *user_data)
{
	(void)handler;
	(void)user_data;

	return HQ_INTEGRATION_ERR_UNSUPPORTED;
}

hq_integration_result_t
hq_integration_status(hq_integration_status_t *out_status)
{
	if (out_status == NULL) {
		return HQ_INTEGRATION_ERR_INVALID_ARGUMENT;
	}

	/* An integration that never initialized has no session, no handler and
	 * no counters to report. */
	out_status->connection = HQ_INTEGRATION_CONNECTION_OFFLINE;
	out_status->initialized = false;
	out_status->command_handler_set = false;
	out_status->last_error = 0;
	out_status->published_states = 0u;
	out_status->received_commands = 0u;

	return HQ_INTEGRATION_OK;
}
