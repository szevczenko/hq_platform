/*
 * Test double for the ESP-IDF 5.5 esp_driver_twai type header
 *
 * Mirrors the members of the real esp_twai_types.h / hal/twai_types.h that the
 * CAN HAL backend uses, with the same names and layout of the frame header
 * (anonymous flag bit-field struct), so the backend source compiles
 * unchanged against it.
 */

#ifndef MOCK_ESP_TWAI_TYPES_H
#define MOCK_ESP_TWAI_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TWAI_STD_ID_MASK 0x000007FFU
#define TWAI_EXT_ID_MASK 0x1FFFFFFFU
#define TWAI_FRAME_MAX_LEN 8

typedef struct twai_node_base *twai_node_handle_t;

typedef enum {
	TWAI_ERROR_ACTIVE,
	TWAI_ERROR_WARNING,
	TWAI_ERROR_PASSIVE,
	TWAI_ERROR_BUS_OFF,
} twai_error_state_t;

typedef union {
	struct {
		uint32_t arb_lost : 1;
		uint32_t bit_err : 1;
		uint32_t form_err : 1;
		uint32_t stuff_err : 1;
		uint32_t ack_err : 1;
	};
	uint32_t val;
} twai_error_flags_t;

typedef int twai_clock_source_t;

typedef struct {
	uint32_t bitrate;
	uint16_t sp_permill;
	uint16_t ssp_permill;
} twai_timing_basic_config_t;

typedef struct {
	uint32_t id;
	uint16_t dlc;
	struct {
		uint32_t ide : 1;
		uint32_t rtr : 1;
		uint32_t fdf : 1;
		uint32_t brs : 1;
		uint32_t esi : 1;
	};
	union {
		uint64_t timestamp;
		uint64_t trigger_time;
	};
} twai_frame_header_t;

typedef struct {
	twai_frame_header_t header;
	uint8_t *buffer;
	size_t buffer_len;
} twai_frame_t;

typedef struct {
	twai_error_state_t state;
	uint16_t tx_error_count;
	uint16_t rx_error_count;
	uint32_t tx_queue_remaining;
} twai_node_status_t;

typedef struct {
	uint32_t bus_err_num;
} twai_node_record_t;

typedef struct {
	bool is_tx_success;
	const twai_frame_t *done_tx_frame;
} twai_tx_done_event_data_t;

typedef struct {
	int unused;
} twai_rx_done_event_data_t;

typedef struct {
	twai_error_state_t old_sta;
	twai_error_state_t new_sta;
} twai_state_change_event_data_t;

typedef struct {
	twai_error_flags_t err_flags;
} twai_error_event_data_t;

typedef struct {
	bool (*on_tx_done)(twai_node_handle_t handle,
			   const twai_tx_done_event_data_t *edata, void *user_ctx);
	bool (*on_rx_done)(twai_node_handle_t handle,
			   const twai_rx_done_event_data_t *edata, void *user_ctx);
	bool (*on_state_change)(twai_node_handle_t handle,
				const twai_state_change_event_data_t *edata,
				void *user_ctx);
	bool (*on_error)(twai_node_handle_t handle,
			 const twai_error_event_data_t *edata, void *user_ctx);
} twai_event_callbacks_t;

#endif /* MOCK_ESP_TWAI_TYPES_H */
