#include "hq_j1939.h"

#include <string.h>

#include "osal_task.h"

/* Protocol constants (SAE J1939-21 / -81). */
#define CLAIM_WAIT_DEFAULT_MS 250u
#define TP_T1_MS 750u /* between data packets */
#define TP_T2_MS 1250u /* after CTS until the first data packet */
#define TP_T3_MS 1250u /* sender: waiting for CTS or the end-of-message ack */
#define TP_T4_MS 1050u /* sender: hold after CTS(0) */
#define TP_BAM_PACE_MS 50u

#define TP_CM_RTS 16u
#define TP_CM_CTS 17u
#define TP_CM_EOM_ACK 19u
#define TP_CM_BAM 32u
#define TP_CM_ABORT 255u

#define ABORT_BUSY 1u
#define ABORT_RESOURCES 2u
#define ABORT_TIMEOUT 3u
#define ABORT_BAD_SEQUENCE 7u

#define TP_PRIORITY 7u
#define CLAIM_PRIORITY 6u
#define NAME_ARBITRARY_ADDRESS (1ull << 63)

#define STATE_INITIALIZED 1
#define STATE_STARTED 2

/* ---- helpers ------------------------------------------------------------ */

static uint32_t now_ms(const hq_j1939_t *j)
{
	if (j->config.now_ms != NULL)
		return j->config.now_ms(j->config.now_ms_context);
	return osal_task_get_time_ms();
}

static bool reached(uint32_t now, uint32_t deadline)
{
	return (int32_t)(now - deadline) >= 0;
}

static void lock(hq_j1939_t *j)
{
	(void)osal_mutex_take(j->lock);
}

static void unlock(hq_j1939_t *j)
{
	(void)osal_mutex_give(j->lock);
}

static bool pgn_is_pdu1(uint32_t pgn)
{
	return ((pgn >> 8) & 0xFFu) < 240u;
}

static uint32_t make_id(uint8_t priority, uint32_t pgn, uint8_t destination,
			uint8_t source)
{
	uint32_t field = pgn & 0x3FFFFu;

	if (pgn_is_pdu1(pgn))
		field = (field & 0x3FF00u) | destination;
	return ((uint32_t)priority << 26) | (field << 8) | source;
}

static bool send_frame(hq_j1939_t *j, uint8_t priority, uint32_t pgn,
		       uint8_t destination, uint8_t source, const uint8_t *data,
		       uint8_t length)
{
	hal_can_frame_t frame;

	memset(&frame, 0, sizeof(frame));
	frame.extended = true;
	frame.id = make_id(priority, pgn, destination, source);
	frame.len = length;
	if (length > 0u)
		memcpy(frame.data, data, length);
	/* Never block: this runs under the lock and on the receive task. */
	return hq_can_send(j->config.can, &frame, 0) == HQ_CAN_OK;
}

static void put_pgn(uint8_t *out, uint32_t pgn)
{
	out[0] = (uint8_t)(pgn & 0xFFu);
	out[1] = (uint8_t)((pgn >> 8) & 0xFFu);
	out[2] = (uint8_t)((pgn >> 16) & 0xFFu);
}

static uint32_t get_pgn(const uint8_t *in)
{
	return (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
	       ((uint32_t)in[2] << 16);
}

static uint64_t get_name(const uint8_t *in)
{
	uint64_t name = 0;
	int i;

	for (i = 7; i >= 0; i--)
		name = (name << 8) | in[i];
	return name;
}

static void put_name(uint8_t *out, uint64_t name)
{
	int i;

	for (i = 0; i < 8; i++)
		out[i] = (uint8_t)(name >> (8 * i));
}

static void seen_set(hq_j1939_t *j, uint8_t address)
{
	j->seen_claims[address >> 5] |= 1u << (address & 31u);
}

static bool seen_get(const hq_j1939_t *j, uint8_t address)
{
	return (j->seen_claims[address >> 5] & (1u << (address & 31u))) != 0u;
}

/* What to do after the lock is released. */
typedef struct deferred {
	bool claim;
	hq_j1939_claim_state_t claim_state;
	uint8_t claim_address;
	bool tx_done;
	uint32_t tx_pgn;
	hq_j1939_result_t tx_result;
	bool message;
	hq_j1939_msg_t msg;
	int rx_slot; /* completed TP message to free after delivery, or -1 */
} deferred_t;

static void deferred_init(deferred_t *d)
{
	memset(d, 0, sizeof(*d));
	d->rx_slot = -1;
}

static void run_deferred(hq_j1939_t *j, deferred_t *d)
{
	if (d->claim && j->config.on_claim != NULL)
		j->config.on_claim(j, d->claim_state, d->claim_address,
				   j->config.on_claim_user);
	if (d->tx_done && j->config.on_tx_done != NULL)
		j->config.on_tx_done(j, d->tx_pgn, d->tx_result,
				     j->config.on_tx_done_user);
	if (d->message && j->config.on_message != NULL)
		j->config.on_message(j, &d->msg, j->config.on_message_user);
	if (d->rx_slot >= 0) {
		lock(j);
		j->rx[d->rx_slot].used = false;
		j->rx[d->rx_slot].delivering = false;
		unlock(j);
	}
}

/* ---- NAME --------------------------------------------------------------- */

hq_j1939_name_t hq_j1939_name_pack(const hq_j1939_name_fields_t *f)
{
	hq_j1939_name_t name;

	if (f == NULL)
		return 0;
	name = (uint64_t)(f->identity_number & 0x1FFFFFu);
	name |= (uint64_t)(f->manufacturer_code & 0x7FFu) << 21;
	name |= (uint64_t)(f->ecu_instance & 0x7u) << 32;
	name |= (uint64_t)(f->function_instance & 0x1Fu) << 35;
	name |= (uint64_t)f->function << 40;
	name |= (uint64_t)(f->vehicle_system & 0x7Fu) << 49;
	name |= (uint64_t)(f->vehicle_system_instance & 0xFu) << 56;
	name |= (uint64_t)(f->industry_group & 0x7u) << 60;
	if (f->arbitrary_address_capable)
		name |= NAME_ARBITRARY_ADDRESS;
	return name;
}

/* ---- lifecycle ---------------------------------------------------------- */

void hq_j1939_config_default(hq_j1939_config_t *config, hq_can_t *can,
			     hq_j1939_name_t name)
{
	if (config == NULL)
		return;
	memset(config, 0, sizeof(*config));
	config->can = can;
	config->name = name;
	config->preferred_address = 128u;
	config->claim_wait_ms = CLAIM_WAIT_DEFAULT_MS;
}

hq_j1939_result_t hq_j1939_init(hq_j1939_t *j, const hq_j1939_config_t *config)
{
	if (j == NULL || config == NULL || config->can == NULL ||
	    config->preferred_address >= HQ_J1939_ADDRESS_NULL)
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	if (j->state != 0)
		return HQ_J1939_ERR_STATE;

	memset(j, 0, sizeof(*j));
	j->config = *config;
	if (j->config.claim_wait_ms == 0u)
		j->config.claim_wait_ms = CLAIM_WAIT_DEFAULT_MS;
	j->consumer = HQ_CAN_CONSUMER_INVALID;
	j->address = HQ_J1939_ADDRESS_NULL;
	j->info.address = HQ_J1939_ADDRESS_NULL;
	if (osal_mutex_create(&j->lock, "j1939") != OSAL_SUCCESS) {
		memset(j, 0, sizeof(*j));
		return HQ_J1939_ERR_NO_RESOURCE;
	}
	j->state = STATE_INITIALIZED;
	return HQ_J1939_OK;
}

hq_j1939_result_t hq_j1939_deinit(hq_j1939_t *j)
{
	if (j == NULL)
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	if (j->state == 0)
		return HQ_J1939_OK;
	if (j->state == STATE_STARTED)
		(void)hq_j1939_stop(j);
	(void)osal_mutex_delete(j->lock);
	memset(j, 0, sizeof(*j));
	return HQ_J1939_OK;
}

static void on_frame(hq_can_t *can, const hal_can_frame_t *frame, void *user);

static void send_claim_locked(hq_j1939_t *j, uint8_t source)
{
	uint8_t data[8];

	put_name(data, j->config.name);
	(void)send_frame(j, CLAIM_PRIORITY, HQ_J1939_PGN_ADDRESS_CLAIMED,
			 HQ_J1939_ADDRESS_GLOBAL, source, data, 8);
}

hq_j1939_result_t hq_j1939_start(hq_j1939_t *j)
{
	hal_can_filter_t filter;
	hq_can_consumer_t consumer;

	if (j == NULL)
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	if (j->state != STATE_INITIALIZED)
		return HQ_J1939_ERR_STATE;

	/* Every extended frame; the stack decodes the identifier itself. */
	filter.extended = true;
	filter.id = 0;
	filter.mask = 0;
	lock(j);
	j->state = STATE_STARTED; /* the callback may run as soon as we subscribe */
	j->address = j->config.preferred_address;
	j->claim_state = HQ_J1939_CLAIM_CLAIMING;
	j->claim_deadline_ms = now_ms(j) + j->config.claim_wait_ms;
	unlock(j);

	if (hq_can_subscribe(j->config.can, &filter, on_frame, j, &consumer) !=
	    HQ_CAN_OK) {
		lock(j);
		j->state = STATE_INITIALIZED;
		j->claim_state = HQ_J1939_CLAIM_IDLE;
		j->address = HQ_J1939_ADDRESS_NULL;
		unlock(j);
		return HQ_J1939_ERR_NO_RESOURCE;
	}
	lock(j);
	j->consumer = consumer;
	send_claim_locked(j, j->address);
	unlock(j);
	return HQ_J1939_OK;
}

hq_j1939_result_t hq_j1939_stop(hq_j1939_t *j)
{
	size_t i;

	if (j == NULL)
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	if (j->state != STATE_STARTED)
		return HQ_J1939_ERR_STATE;

	lock(j);
	j->state = STATE_INITIALIZED;
	unlock(j);
	if (j->consumer != HQ_CAN_CONSUMER_INVALID)
		(void)hq_can_unsubscribe(j->config.can, j->consumer);
	lock(j);
	j->consumer = HQ_CAN_CONSUMER_INVALID;
	j->claim_state = HQ_J1939_CLAIM_IDLE;
	j->address = HQ_J1939_ADDRESS_NULL;
	memset(&j->tx, 0, sizeof(j->tx));
	for (i = 0; i < HQ_J1939_RX_SESSIONS; i++) {
		if (!j->rx[i].delivering)
			j->rx[i].used = false;
	}
	unlock(j);
	return HQ_J1939_OK;
}

hq_j1939_result_t hq_j1939_get_info(hq_j1939_t *j, hq_j1939_info_t *info)
{
	if (j == NULL || info == NULL)
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	if (j->state == 0)
		return HQ_J1939_ERR_STATE;
	lock(j);
	*info = j->info;
	info->claim_state = j->claim_state;
	info->address = j->claim_state == HQ_J1939_CLAIM_CLAIMED ?
				j->address :
				HQ_J1939_ADDRESS_NULL;
	unlock(j);
	return HQ_J1939_OK;
}

const char *hq_j1939_claim_state_name(hq_j1939_claim_state_t state)
{
	switch (state) {
	case HQ_J1939_CLAIM_IDLE:
		return "idle";
	case HQ_J1939_CLAIM_CLAIMING:
		return "claiming";
	case HQ_J1939_CLAIM_CLAIMED:
		return "claimed";
	case HQ_J1939_CLAIM_CANNOT_CLAIM:
		return "cannot-claim";
	}
	return "?";
}

/* ---- transport protocol: sending ---------------------------------------- */

static void tx_finish_locked(hq_j1939_t *j, hq_j1939_result_t result,
			     deferred_t *d)
{
	d->tx_done = true;
	d->tx_pgn = j->tx.pgn;
	d->tx_result = result;
	if (result != HQ_J1939_OK)
		j->info.tx_tp_failed++;
	memset(&j->tx, 0, sizeof(j->tx));
}

static bool tx_send_data_locked(hq_j1939_t *j)
{
	uint8_t frame[8];
	size_t offset = (size_t)(j->tx.next_seq - 1u) * 7u;
	size_t n = j->tx.size - offset;

	if (n > 7u)
		n = 7u;
	memset(frame, 0xFF, sizeof(frame));
	frame[0] = j->tx.next_seq;
	memcpy(&frame[1], &j->tx.data[offset], n);
	return send_frame(j, j->tx.priority, HQ_J1939_PGN_TP_DT,
			  j->tx.destination, j->address, frame, 8);
}

static void tx_abort_locked(hq_j1939_t *j, uint8_t reason)
{
	uint8_t frame[8] = { TP_CM_ABORT, reason, 0xFF, 0xFF, 0xFF, 0, 0, 0 };

	put_pgn(&frame[5], j->tx.pgn);
	(void)send_frame(j, TP_PRIORITY, HQ_J1939_PGN_TP_CM, j->tx.destination,
			 j->address, frame, 8);
}

static void tx_poll_locked(hq_j1939_t *j, uint32_t now, deferred_t *d)
{
	hq_j1939_tx_session_t *tx = &j->tx;

	switch (tx->phase) {
	case HQ_J1939_TX_NONE:
	case HQ_J1939_TX_ANNOUNCE:
		break;
	case HQ_J1939_TX_WAIT_CTS:
	case HQ_J1939_TX_WAIT_ACK:
		if (reached(now, tx->deadline_ms)) {
			tx_abort_locked(j, ABORT_TIMEOUT);
			tx_finish_locked(j, HQ_J1939_ERR_TIMEOUT, d);
		}
		break;
	case HQ_J1939_TX_SEND_DATA:
		if (tx->bam) {
			if (!reached(now, tx->next_send_ms))
				break;
			if (!tx_send_data_locked(j))
				break; /* retry on the next poll */
			tx->next_seq++;
			tx->next_send_ms = now + TP_BAM_PACE_MS;
			if (tx->next_seq > tx->packets)
				tx_finish_locked(j, HQ_J1939_OK, d);
			break;
		}
		while (tx->cts_left > 0u && tx->next_seq <= tx->packets) {
			if (!tx_send_data_locked(j))
				break;
			tx->cts_left--;
			tx->next_seq++;
		}
		if (tx->cts_left == 0u || tx->next_seq > tx->packets) {
			tx->phase = tx->next_seq > tx->packets ?
					    HQ_J1939_TX_WAIT_ACK :
					    HQ_J1939_TX_WAIT_CTS;
			tx->deadline_ms = now + TP_T3_MS;
		}
		break;
	}
}

static hq_j1939_result_t send_multipacket(hq_j1939_t *j, uint32_t pgn,
					  uint8_t priority,
					  uint8_t destination,
					  const uint8_t *data, size_t length)
{
	hq_j1939_tx_session_t *tx = &j->tx;
	uint8_t frame[8];
	uint32_t now;

	if (tx->phase != HQ_J1939_TX_NONE)
		return HQ_J1939_ERR_BUSY;

	memset(tx, 0, sizeof(*tx));
	memcpy(tx->data, data, length);
	tx->bam = destination == HQ_J1939_ADDRESS_GLOBAL;
	tx->destination = destination;
	tx->priority = priority;
	tx->pgn = pgn;
	tx->size = (uint16_t)length;
	tx->packets = (uint8_t)((length + 6u) / 7u);
	tx->next_seq = 1u;

	frame[0] = tx->bam ? TP_CM_BAM : TP_CM_RTS;
	frame[1] = (uint8_t)(length & 0xFFu);
	frame[2] = (uint8_t)(length >> 8);
	frame[3] = tx->packets;
	frame[4] = 0xFF; /* RTS: no limit of packets per CTS */
	put_pgn(&frame[5], pgn);
	if (!send_frame(j, TP_PRIORITY, HQ_J1939_PGN_TP_CM, destination,
			j->address, frame, 8)) {
		memset(tx, 0, sizeof(*tx));
		return HQ_J1939_ERR_CAN;
	}

	now = now_ms(j);
	if (tx->bam) {
		tx->phase = HQ_J1939_TX_SEND_DATA;
		tx->next_send_ms = now + TP_BAM_PACE_MS;
	} else {
		tx->phase = HQ_J1939_TX_WAIT_CTS;
		tx->deadline_ms = now + TP_T3_MS;
	}
	return HQ_J1939_OK;
}

hq_j1939_result_t hq_j1939_send(hq_j1939_t *j, uint32_t pgn, uint8_t priority,
				uint8_t destination, const uint8_t *data,
				size_t length)
{
	hq_j1939_result_t result;

	if (j == NULL || (data == NULL && length > 0u) || priority > 7u ||
	    pgn > 0x3FFFFu ||
	    (pgn_is_pdu1(pgn) && (pgn & 0xFFu) != 0u))
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	if (length > HQ_J1939_MAX_MESSAGE)
		return HQ_J1939_ERR_TOO_LONG;
	if (j->state != STATE_STARTED)
		return HQ_J1939_ERR_STATE;

	lock(j);
	if (j->claim_state != HQ_J1939_CLAIM_CLAIMED) {
		unlock(j);
		return HQ_J1939_ERR_NOT_CLAIMED;
	}
	if (length <= 8u) {
		result = send_frame(j, priority, pgn, destination, j->address,
				    data, (uint8_t)length) ?
				 HQ_J1939_OK :
				 HQ_J1939_ERR_CAN;
	} else {
		result = send_multipacket(j, pgn, priority, destination, data,
					  length);
	}
	if (result == HQ_J1939_OK)
		j->info.tx_messages++;
	unlock(j);
	return result;
}

hq_j1939_result_t hq_j1939_request(hq_j1939_t *j, uint32_t pgn,
				   uint8_t destination)
{
	uint8_t data[3];

	if (pgn > 0x3FFFFu)
		return HQ_J1939_ERR_INVALID_ARGUMENT;
	put_pgn(data, pgn);
	return hq_j1939_send(j, HQ_J1939_PGN_REQUEST, 6u, destination, data, 3);
}

/* ---- poll --------------------------------------------------------------- */

void hq_j1939_poll(hq_j1939_t *j)
{
	deferred_t d;
	uint32_t now;
	size_t i;

	if (j == NULL || j->state != STATE_STARTED)
		return;
	deferred_init(&d);
	now = now_ms(j);

	lock(j);
	if (j->claim_state == HQ_J1939_CLAIM_CLAIMING &&
	    reached(now, j->claim_deadline_ms)) {
		j->claim_state = HQ_J1939_CLAIM_CLAIMED;
		d.claim = true;
		d.claim_state = HQ_J1939_CLAIM_CLAIMED;
		d.claim_address = j->address;
	}
	if (j->claim_state == HQ_J1939_CLAIM_CLAIMED)
		tx_poll_locked(j, now, &d);

	for (i = 0; i < HQ_J1939_RX_SESSIONS; i++) {
		hq_j1939_rx_session_t *s = &j->rx[i];

		if (!s->used || s->delivering || !reached(now, s->deadline_ms))
			continue;
		if (!s->bam) {
			uint8_t abort_frame[8] = { TP_CM_ABORT, ABORT_TIMEOUT,
						   0xFF, 0xFF, 0xFF, 0, 0, 0 };

			put_pgn(&abort_frame[5], s->pgn);
			(void)send_frame(j, TP_PRIORITY, HQ_J1939_PGN_TP_CM,
					 s->source, j->address, abort_frame, 8);
		}
		s->used = false;
		j->info.rx_tp_aborted++;
	}
	unlock(j);
	run_deferred(j, &d);
}

/* ---- receive ------------------------------------------------------------ */

static void claim_lost_locked(hq_j1939_t *j, uint32_t now, deferred_t *d)
{
	uint8_t old = j->address;
	unsigned candidate;

	if ((j->config.name & NAME_ARBITRARY_ADDRESS) != 0u) {
		for (candidate = 128u; candidate <= 247u; candidate++) {
			if (candidate != old &&
			    !seen_get(j, (uint8_t)candidate)) {
				j->address = (uint8_t)candidate;
				j->claim_state = HQ_J1939_CLAIM_CLAIMING;
				j->claim_deadline_ms = now + j->config.claim_wait_ms;
				send_claim_locked(j, j->address);
				d->claim = true;
				d->claim_state = HQ_J1939_CLAIM_CLAIMING;
				d->claim_address = j->address;
				return;
			}
		}
	}
	/* Cannot claim: announce it from the null address and fall silent. */
	j->claim_state = HQ_J1939_CLAIM_CANNOT_CLAIM;
	j->address = HQ_J1939_ADDRESS_NULL;
	send_claim_locked(j, HQ_J1939_ADDRESS_NULL);
	memset(&j->tx, 0, sizeof(j->tx));
	d->claim = true;
	d->claim_state = HQ_J1939_CLAIM_CANNOT_CLAIM;
	d->claim_address = HQ_J1939_ADDRESS_NULL;
}

static void on_address_claim_locked(hq_j1939_t *j, uint8_t source,
				    const hal_can_frame_t *frame, uint32_t now,
				    deferred_t *d)
{
	uint64_t other;

	if (frame->len < 8u || source >= HQ_J1939_ADDRESS_NULL)
		return;
	seen_set(j, source);
	if ((j->claim_state != HQ_J1939_CLAIM_CLAIMING &&
	     j->claim_state != HQ_J1939_CLAIM_CLAIMED) ||
	    source != j->address)
		return;

	other = get_name(frame->data);
	if (other < j->config.name || other == j->config.name)
		claim_lost_locked(j, now, d);
	else
		send_claim_locked(j, j->address); /* defend the address */
}

static void on_request_locked(hq_j1939_t *j, const hal_can_frame_t *frame)
{
	if (frame->len < 3u || get_pgn(frame->data) != HQ_J1939_PGN_ADDRESS_CLAIMED)
		return;
	if (j->claim_state == HQ_J1939_CLAIM_CLAIMING ||
	    j->claim_state == HQ_J1939_CLAIM_CLAIMED)
		send_claim_locked(j, j->address);
	else if (j->claim_state == HQ_J1939_CLAIM_CANNOT_CLAIM)
		send_claim_locked(j, HQ_J1939_ADDRESS_NULL);
}

static void tx_on_cm_locked(hq_j1939_t *j, uint8_t source,
			    const hal_can_frame_t *frame, uint32_t now,
			    deferred_t *d)
{
	hq_j1939_tx_session_t *tx = &j->tx;
	const uint8_t *b = frame->data;

	if (tx->phase == HQ_J1939_TX_NONE || tx->bam ||
	    source != tx->destination || get_pgn(&b[5]) != tx->pgn)
		return;

	switch (b[0]) {
	case TP_CM_CTS:
		if (tx->phase != HQ_J1939_TX_WAIT_CTS &&
		    tx->phase != HQ_J1939_TX_SEND_DATA)
			return;
		if (b[1] == 0u) { /* hold */
			tx->phase = HQ_J1939_TX_WAIT_CTS;
			tx->deadline_ms = now + TP_T4_MS;
		} else if (b[2] >= 1u && b[2] <= tx->packets) {
			tx->next_seq = b[2];
			tx->cts_left = b[1];
			tx->phase = HQ_J1939_TX_SEND_DATA;
		}
		break;
	case TP_CM_EOM_ACK:
		tx_finish_locked(j, HQ_J1939_OK, d);
		break;
	case TP_CM_ABORT:
		tx_finish_locked(j, HQ_J1939_ERR_ABORTED, d);
		break;
	default:
		break;
	}
}

static hq_j1939_rx_session_t *rx_find_locked(hq_j1939_t *j, uint8_t source,
					     bool bam)
{
	size_t i;

	for (i = 0; i < HQ_J1939_RX_SESSIONS; i++) {
		if (j->rx[i].used && j->rx[i].source == source &&
		    j->rx[i].bam == bam)
			return &j->rx[i];
	}
	return NULL;
}

static hq_j1939_rx_session_t *rx_alloc_locked(hq_j1939_t *j)
{
	size_t i;

	for (i = 0; i < HQ_J1939_RX_SESSIONS; i++) {
		if (!j->rx[i].used)
			return &j->rx[i];
	}
	return NULL;
}

static void rx_send_abort_locked(hq_j1939_t *j, uint8_t destination,
				 uint32_t pgn, uint8_t reason)
{
	uint8_t frame[8] = { TP_CM_ABORT, reason, 0xFF, 0xFF, 0xFF, 0, 0, 0 };

	put_pgn(&frame[5], pgn);
	(void)send_frame(j, TP_PRIORITY, HQ_J1939_PGN_TP_CM, destination,
			 j->address, frame, 8);
}

static void rx_on_cm_locked(hq_j1939_t *j, uint8_t source, uint8_t destination,
			    uint8_t priority, const hal_can_frame_t *frame,
			    uint32_t now)
{
	const uint8_t *b = frame->data;
	hq_j1939_rx_session_t *s;
	uint16_t size;
	uint32_t pgn;
	bool bam = b[0] == TP_CM_BAM;

	if (b[0] == TP_CM_ABORT) {
		s = rx_find_locked(j, source, false);
		if (s != NULL && !s->delivering && s->pgn == get_pgn(&b[5])) {
			s->used = false;
			j->info.rx_tp_aborted++;
		}
		return;
	}
	if (b[0] != TP_CM_RTS && b[0] != TP_CM_BAM)
		return;
	if ((bam && destination != HQ_J1939_ADDRESS_GLOBAL) ||
	    (!bam && destination != j->address))
		return;

	size = (uint16_t)(b[1] | ((uint16_t)b[2] << 8));
	pgn = get_pgn(&b[5]);
	if (size < 9u || size > HQ_J1939_TP_MAX_MESSAGE ||
	    b[3] != (uint8_t)((size + 6u) / 7u)) {
		if (!bam)
			rx_send_abort_locked(j, source, pgn, ABORT_RESOURCES);
		j->info.rx_tp_aborted++;
		return;
	}

	s = rx_find_locked(j, source, bam);
	if (s != NULL && !s->delivering) {
		/* A new announcement replaces an unfinished transfer. */
		s->used = false;
		j->info.rx_tp_aborted++;
	} else if (s != NULL) {
		if (!bam)
			rx_send_abort_locked(j, source, pgn, ABORT_BUSY);
		return;
	}
	if (size > HQ_J1939_MAX_MESSAGE || (s = rx_alloc_locked(j)) == NULL) {
		if (!bam)
			rx_send_abort_locked(j, source, pgn, ABORT_RESOURCES);
		j->info.rx_tp_aborted++;
		return;
	}

	memset(s, 0, sizeof(*s));
	s->used = true;
	s->bam = bam;
	s->source = source;
	s->destination = destination;
	s->priority = priority;
	s->pgn = pgn;
	s->size = size;
	s->packets = b[3];
	s->next_seq = 1u;
	if (bam) {
		s->deadline_ms = now + TP_T1_MS;
	} else {
		uint8_t cts[8] = { TP_CM_CTS, 0, 1u, 0xFF, 0xFF, 0, 0, 0 };

		cts[1] = s->packets;
		put_pgn(&cts[5], pgn);
		s->deadline_ms = now + TP_T2_MS;
		(void)send_frame(j, TP_PRIORITY, HQ_J1939_PGN_TP_CM, source,
				 j->address, cts, 8);
	}
}

static void rx_on_dt_locked(hq_j1939_t *j, uint8_t source, uint8_t destination,
			    const hal_can_frame_t *frame, uint32_t now,
			    deferred_t *d)
{
	hq_j1939_rx_session_t *s;
	bool bam = destination == HQ_J1939_ADDRESS_GLOBAL;
	size_t offset;
	size_t n;

	if (frame->len < 8u)
		return;
	s = rx_find_locked(j, source, bam);
	if (s == NULL || s->delivering)
		return;
	if (!bam && destination != j->address)
		return;

	if (frame->data[0] != s->next_seq) {
		if (!bam)
			rx_send_abort_locked(j, source, s->pgn,
					     ABORT_BAD_SEQUENCE);
		s->used = false;
		j->info.rx_tp_aborted++;
		return;
	}
	offset = (size_t)(s->next_seq - 1u) * 7u;
	n = s->size - offset;
	if (n > 7u)
		n = 7u;
	memcpy(&s->data[offset], &frame->data[1], n);
	s->next_seq++;
	s->deadline_ms = now + TP_T1_MS;
	if (s->next_seq <= s->packets)
		return;

	if (!s->bam) {
		uint8_t ack[8] = { TP_CM_EOM_ACK, 0, 0, 0, 0xFF, 0, 0, 0 };

		ack[1] = (uint8_t)(s->size & 0xFFu);
		ack[2] = (uint8_t)(s->size >> 8);
		ack[3] = s->packets;
		put_pgn(&ack[5], s->pgn);
		(void)send_frame(j, TP_PRIORITY, HQ_J1939_PGN_TP_CM, s->source,
				 j->address, ack, 8);
	}
	j->info.rx_tp_completed++;
	j->info.rx_messages++;
	s->delivering = true;
	d->message = true;
	d->rx_slot = (int)(s - j->rx);
	d->msg.pgn = s->pgn;
	d->msg.priority = s->priority;
	d->msg.source = s->source;
	d->msg.destination = s->destination;
	d->msg.data = s->data;
	d->msg.length = s->size;
}

static void on_frame(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	hq_j1939_t *j = user;
	deferred_t d;
	uint32_t id = frame->id;
	uint8_t priority = (uint8_t)((id >> 26) & 7u);
	uint8_t pf = (uint8_t)((id >> 16) & 0xFFu);
	uint8_t source = (uint8_t)(id & 0xFFu);
	uint32_t pgn = (id >> 8) & 0x3FFFFu;
	uint8_t destination = HQ_J1939_ADDRESS_GLOBAL;
	uint32_t now;

	(void)can;
	if (!frame->extended || frame->remote)
		return;
	if (pf < 240u) {
		destination = (uint8_t)((id >> 8) & 0xFFu);
		pgn &= 0x3FF00u;
	}

	deferred_init(&d);
	lock(j);
	if (j->state != STATE_STARTED) {
		unlock(j);
		return;
	}
	now = now_ms(j);

	if (pgn == HQ_J1939_PGN_ADDRESS_CLAIMED) {
		on_address_claim_locked(j, source, frame, now, &d);
	} else if (j->claim_state != HQ_J1939_CLAIM_CLAIMING &&
		   j->claim_state != HQ_J1939_CLAIM_CLAIMED) {
		/* No address: nothing but the claim is processed. */
	} else if (destination != HQ_J1939_ADDRESS_GLOBAL &&
		   destination != j->address) {
		/* Addressed to another node. */
	} else if (pgn == HQ_J1939_PGN_TP_CM && frame->len >= 8u) {
		tx_on_cm_locked(j, source, frame, now, &d);
		rx_on_cm_locked(j, source, destination, priority, frame, now);
	} else if (pgn == HQ_J1939_PGN_TP_DT) {
		rx_on_dt_locked(j, source, destination, frame, now, &d);
	} else {
		if (pgn == HQ_J1939_PGN_REQUEST && frame->len >= 3u &&
		    get_pgn(frame->data) == HQ_J1939_PGN_ADDRESS_CLAIMED)
			on_request_locked(j, frame);
		else {
			d.message = true;
			d.msg.pgn = pgn;
			d.msg.priority = priority;
			d.msg.source = source;
			d.msg.destination = destination;
			d.msg.data = frame->data;
			d.msg.length = frame->len;
			j->info.rx_messages++;
		}
	}
	unlock(j);
	run_deferred(j, &d);
}
