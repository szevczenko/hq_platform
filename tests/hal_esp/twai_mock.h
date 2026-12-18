/*
 * TWAI driver test double - inspection and control API
 *
 * Host-side model of the esp_driver_twai node API used by the CAN HAL backend
 * (src/hal/hq_hal/esp/hal_can_twai.c). It reproduces the two properties of
 * the real driver the backend has to respect:
 *
 *   - twai_node_transmit() stores a POINTER to the frame; the data is read
 *     only when the frame "goes on the bus" (twai_mock_complete_tx()), so a
 *     backend that reuses a frame buffer too early puts wrong bytes on the
 *     wire and the test sees it;
 *   - receive callbacks run in a different context than the reader: the test
 *     injects frames from its own thread with twai_mock_inject_rx(), which
 *     calls on_rx_done exactly as the ISR would.
 */

#ifndef TWAI_MOCK_H
#define TWAI_MOCK_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_twai_onchip.h"

#define TWAI_MOCK_WIRE_MAX 64u

typedef struct twai_mock_wire_frame {
	uint32_t id;
	uint16_t dlc;
	bool ide;
	bool rtr;
	uint8_t data[8];
	size_t buffer_len;
} twai_mock_wire_frame_t;

void twai_mock_reset(void);

/**
 * When set, twai_node_receive_from_isr() on an empty receive buffer returns
 * ESP_OK with the previous frame again instead of an error. Some driver
 * builds behave like this; a backend that reads in a loop then queues the same
 * frame several times, so the test pins the one-read-per-callback rule.
 */
void twai_mock_set_stale_reads(bool enabled);

/* --- failure injection ---------------------------------------------------- */
void twai_mock_fail_new(esp_err_t err);
void twai_mock_fail_enable(esp_err_t err);
void twai_mock_fail_transmit(esp_err_t err);
void twai_mock_fail_recover(esp_err_t err);

/* --- driver state --------------------------------------------------------- */
int twai_mock_nodes_alive(void);
bool twai_mock_enabled(void);
const twai_onchip_node_config_t *twai_mock_config(void);
bool twai_mock_callbacks_registered(void);
int twai_mock_recover_calls(void);
int twai_mock_transmit_calls(void);

/* --- bus side ------------------------------------------------------------- */
/** Frames the driver holds that have not been completed yet. */
unsigned twai_mock_tx_in_flight(void);
/** Finish the oldest queued frame: read it through its pointer, log it, call on_tx_done. */
bool twai_mock_complete_tx(bool success);
unsigned twai_mock_wire_count(void);
const twai_mock_wire_frame_t *twai_mock_wire(unsigned index);

/** Deliver one received frame: queue it in the "hardware FIFO" and call on_rx_done. */
void twai_mock_inject_rx(uint32_t id, bool ext, bool rtr, uint16_t dlc,
			 const uint8_t *data);
/** Change the controller state and report it through on_state_change. */
void twai_mock_set_state(twai_error_state_t state, uint16_t tec, uint16_t rec);

#endif /* TWAI_MOCK_H */
