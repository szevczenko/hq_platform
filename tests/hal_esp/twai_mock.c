/* TWAI driver test double: see twai_mock.h. */

#include "twai_mock.h"

#include <pthread.h>
#include <string.h>

#include "esp_twai.h"

#define FIFO_MAX 64u

struct twai_node_base {
	int unused;
};

typedef struct rx_entry {
	uint32_t id;
	bool ext;
	bool rtr;
	uint16_t dlc;
	uint8_t data[8];
} rx_entry_t;

static struct {
	pthread_mutex_t lock;
	struct twai_node_base node;
	bool alive;
	bool enabled;
	twai_onchip_node_config_t config;
	twai_event_callbacks_t cbs;
	void *user;
	bool cbs_set;
	twai_error_state_t state;
	uint16_t tec;
	uint16_t rec;
	const twai_frame_t *tx[TWAI_MOCK_WIRE_MAX];
	unsigned tx_count;
	twai_mock_wire_frame_t wire[TWAI_MOCK_WIRE_MAX];
	unsigned wire_count;
	rx_entry_t fifo[FIFO_MAX];
	unsigned fifo_head;
	unsigned fifo_count;
	esp_err_t fail_new;
	esp_err_t fail_enable;
	esp_err_t fail_transmit;
	esp_err_t fail_recover;
	bool stale_reads;
	bool have_last;
	rx_entry_t last_rx;
	int nodes_created;
	int nodes_deleted;
	int recover_calls;
	int transmit_calls;
} m = { .lock = PTHREAD_MUTEX_INITIALIZER };

void twai_mock_reset(void)
{
	pthread_mutex_lock(&m.lock);
	memset(&m.node, 0, sizeof(m.node));
	m.alive = false;
	m.enabled = false;
	memset(&m.config, 0, sizeof(m.config));
	memset(&m.cbs, 0, sizeof(m.cbs));
	m.user = NULL;
	m.cbs_set = false;
	m.state = TWAI_ERROR_ACTIVE;
	m.tec = 0;
	m.rec = 0;
	m.tx_count = 0;
	m.wire_count = 0;
	m.fifo_head = 0;
	m.fifo_count = 0;
	m.fail_new = ESP_OK;
	m.fail_enable = ESP_OK;
	m.fail_transmit = ESP_OK;
	m.fail_recover = ESP_OK;
	m.stale_reads = false;
	m.have_last = false;
	m.nodes_created = 0;
	m.nodes_deleted = 0;
	m.recover_calls = 0;
	m.transmit_calls = 0;
	pthread_mutex_unlock(&m.lock);
}

void twai_mock_set_stale_reads(bool enabled)
{
	pthread_mutex_lock(&m.lock);
	m.stale_reads = enabled;
	pthread_mutex_unlock(&m.lock);
}

void twai_mock_fail_new(esp_err_t err) { m.fail_new = err; }
void twai_mock_fail_enable(esp_err_t err) { m.fail_enable = err; }
void twai_mock_fail_transmit(esp_err_t err) { m.fail_transmit = err; }
void twai_mock_fail_recover(esp_err_t err) { m.fail_recover = err; }

int twai_mock_nodes_alive(void) { return m.nodes_created - m.nodes_deleted; }
bool twai_mock_enabled(void) { return m.enabled; }
const twai_onchip_node_config_t *twai_mock_config(void) { return &m.config; }
bool twai_mock_callbacks_registered(void) { return m.cbs_set; }
int twai_mock_recover_calls(void) { return m.recover_calls; }
int twai_mock_transmit_calls(void) { return m.transmit_calls; }

esp_err_t twai_new_node_onchip(const twai_onchip_node_config_t *node_config,
			       twai_node_handle_t *node_ret)
{
	if (node_config == NULL || node_ret == NULL)
		return ESP_ERR_INVALID_ARG;
	if (m.fail_new != ESP_OK)
		return m.fail_new;
	if (m.alive)
		return ESP_ERR_NOT_FOUND;

	pthread_mutex_lock(&m.lock);
	m.config = *node_config;
	m.alive = true;
	m.nodes_created++;
	m.state = TWAI_ERROR_ACTIVE;
	pthread_mutex_unlock(&m.lock);
	*node_ret = &m.node;
	return ESP_OK;
}

esp_err_t twai_node_register_event_callbacks(twai_node_handle_t node,
					     const twai_event_callbacks_t *cbs,
					     void *user_data)
{
	(void)node;
	if (m.enabled)
		return ESP_ERR_INVALID_STATE;
	m.cbs = *cbs;
	m.user = user_data;
	m.cbs_set = true;
	return ESP_OK;
}

esp_err_t twai_node_enable(twai_node_handle_t node)
{
	(void)node;
	if (m.fail_enable != ESP_OK)
		return m.fail_enable;
	m.enabled = true;
	return ESP_OK;
}

esp_err_t twai_node_disable(twai_node_handle_t node)
{
	(void)node;
	m.enabled = false;
	return ESP_OK;
}

esp_err_t twai_node_delete(twai_node_handle_t node)
{
	(void)node;
	if (m.enabled)
		return ESP_ERR_INVALID_STATE; /* the real driver refuses too */
	pthread_mutex_lock(&m.lock);
	m.alive = false;
	m.cbs_set = false;
	m.nodes_deleted++;
	pthread_mutex_unlock(&m.lock);
	return ESP_OK;
}

esp_err_t twai_node_get_info(twai_node_handle_t node,
			     twai_node_status_t *status_ret,
			     twai_node_record_t *statistics_ret)
{
	(void)node;
	if (statistics_ret != NULL)
		memset(statistics_ret, 0, sizeof(*statistics_ret));
	pthread_mutex_lock(&m.lock);
	status_ret->state = m.state;
	status_ret->tx_error_count = m.tec;
	status_ret->rx_error_count = m.rec;
	/* One frame sits in the hardware, depth more wait in the queue. */
	status_ret->tx_queue_remaining =
		m.config.tx_queue_depth + 1u - m.tx_count;
	pthread_mutex_unlock(&m.lock);
	return ESP_OK;
}

esp_err_t twai_node_transmit(twai_node_handle_t node, const twai_frame_t *frame,
			     int timeout_ms)
{
	(void)node;
	(void)timeout_ms;
	m.transmit_calls++;
	if (m.fail_transmit != ESP_OK)
		return m.fail_transmit;
	if (!m.enabled)
		return ESP_ERR_INVALID_STATE;

	pthread_mutex_lock(&m.lock);
	if (m.tx_count >= m.config.tx_queue_depth + 1u ||
	    m.tx_count >= TWAI_MOCK_WIRE_MAX) {
		pthread_mutex_unlock(&m.lock);
		return ESP_ERR_TIMEOUT;
	}
	m.tx[m.tx_count++] = frame; /* a pointer, read later */
	pthread_mutex_unlock(&m.lock);
	return ESP_OK;
}

unsigned twai_mock_tx_in_flight(void)
{
	unsigned n;

	pthread_mutex_lock(&m.lock);
	n = m.tx_count;
	pthread_mutex_unlock(&m.lock);
	return n;
}

bool twai_mock_complete_tx(bool success)
{
	const twai_frame_t *frame;
	twai_mock_wire_frame_t *w;
	twai_tx_done_event_data_t ev;

	pthread_mutex_lock(&m.lock);
	if (m.tx_count == 0) {
		pthread_mutex_unlock(&m.lock);
		return false;
	}
	frame = m.tx[0];
	memmove(&m.tx[0], &m.tx[1], (m.tx_count - 1u) * sizeof(m.tx[0]));
	m.tx_count--;

	/* The frame "goes on the bus" now: read it through its pointer. */
	w = &m.wire[m.wire_count++ % TWAI_MOCK_WIRE_MAX];
	memset(w, 0, sizeof(*w));
	w->id = frame->header.id;
	w->dlc = frame->header.dlc;
	w->ide = frame->header.ide != 0u;
	w->rtr = frame->header.rtr != 0u;
	w->buffer_len = frame->buffer_len;
	if (frame->buffer != NULL && frame->buffer_len > 0u)
		memcpy(w->data, frame->buffer,
		       frame->buffer_len > 8u ? 8u : frame->buffer_len);
	pthread_mutex_unlock(&m.lock);

	ev.is_tx_success = success;
	ev.done_tx_frame = frame;
	if (m.cbs.on_tx_done != NULL)
		(void)m.cbs.on_tx_done(&m.node, &ev, m.user);
	return true;
}

unsigned twai_mock_wire_count(void) { return m.wire_count; }

const twai_mock_wire_frame_t *twai_mock_wire(unsigned index)
{
	return &m.wire[index % TWAI_MOCK_WIRE_MAX];
}

esp_err_t twai_node_receive_from_isr(twai_node_handle_t node,
				     twai_frame_t *rx_frame)
{
	rx_entry_t e;

	(void)node;
	pthread_mutex_lock(&m.lock);
	if (m.fifo_count == 0) {
		if (!(m.stale_reads && m.have_last)) {
			pthread_mutex_unlock(&m.lock);
			return ESP_ERR_NOT_FOUND;
		}
		e = m.last_rx; /* stale: the previous frame again */
	} else {
		e = m.fifo[m.fifo_head];
		m.fifo_head = (m.fifo_head + 1u) % FIFO_MAX;
		m.fifo_count--;
		m.last_rx = e;
		m.have_last = true;
	}
	pthread_mutex_unlock(&m.lock);

	rx_frame->header.id = e.id;
	rx_frame->header.dlc = e.dlc;
	rx_frame->header.ide = e.ext ? 1u : 0u;
	rx_frame->header.rtr = e.rtr ? 1u : 0u;
	if (rx_frame->buffer != NULL && !e.rtr)
		memcpy(rx_frame->buffer, e.data,
		       rx_frame->buffer_len < 8u ? rx_frame->buffer_len : 8u);
	return ESP_OK;
}

void twai_mock_inject_rx(uint32_t id, bool ext, bool rtr, uint16_t dlc,
			 const uint8_t *data)
{
	twai_rx_done_event_data_t ev = { 0 };
	rx_entry_t *e;

	pthread_mutex_lock(&m.lock);
	e = &m.fifo[(m.fifo_head + m.fifo_count) % FIFO_MAX];
	memset(e, 0, sizeof(*e));
	e->id = id;
	e->ext = ext;
	e->rtr = rtr;
	e->dlc = dlc;
	if (data != NULL)
		memcpy(e->data, data, dlc > 8u ? 8u : dlc);
	m.fifo_count++;
	pthread_mutex_unlock(&m.lock);

	if (m.cbs.on_rx_done != NULL)
		(void)m.cbs.on_rx_done(&m.node, &ev, m.user);
}

void twai_mock_set_state(twai_error_state_t state, uint16_t tec, uint16_t rec)
{
	twai_state_change_event_data_t ev;

	pthread_mutex_lock(&m.lock);
	ev.old_sta = m.state;
	ev.new_sta = state;
	m.state = state;
	m.tec = tec;
	m.rec = rec;
	pthread_mutex_unlock(&m.lock);
	if (m.cbs.on_state_change != NULL)
		(void)m.cbs.on_state_change(&m.node, &ev, m.user);
}

esp_err_t twai_node_recover(twai_node_handle_t node)
{
	(void)node;
	m.recover_calls++;
	if (m.fail_recover != ESP_OK)
		return m.fail_recover;
	if (m.state != TWAI_ERROR_BUS_OFF)
		return ESP_ERR_INVALID_STATE;
	twai_mock_set_state(TWAI_ERROR_ACTIVE, 0, 0);
	return ESP_OK;
}
