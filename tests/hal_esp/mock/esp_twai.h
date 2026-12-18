/* Test double for esp_twai.h: the node API surface the CAN HAL backend calls. */
#ifndef MOCK_ESP_TWAI_H
#define MOCK_ESP_TWAI_H

#include "esp_err.h"
#include "esp_twai_types.h"

esp_err_t twai_node_enable(twai_node_handle_t node);
esp_err_t twai_node_disable(twai_node_handle_t node);
esp_err_t twai_node_recover(twai_node_handle_t node);
esp_err_t twai_node_delete(twai_node_handle_t node);
esp_err_t twai_node_register_event_callbacks(twai_node_handle_t node,
					     const twai_event_callbacks_t *cbs,
					     void *user_data);
esp_err_t twai_node_get_info(twai_node_handle_t node,
			     twai_node_status_t *status_ret,
			     twai_node_record_t *statistics_ret);
esp_err_t twai_node_transmit(twai_node_handle_t node, const twai_frame_t *frame,
			     int timeout_ms);
esp_err_t twai_node_receive_from_isr(twai_node_handle_t node,
				     twai_frame_t *rx_frame);

#endif /* MOCK_ESP_TWAI_H */
