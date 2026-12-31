/**
 *******************************************************************************
 * @file    mqtt_backend_mongoose.c
 * @author  Dmytro Shevchenko
 * @brief   Mongoose transport backend of the hq_mqtt component
 *******************************************************************************
 *
 * This is the only translation unit of hq_mqtt that includes mongoose.h: the
 * MQTT application layer (mqtt_app.c) talks to the MQTT backend contract in
 * private/mqtt_backend.h, so the public hq_mqtt API stays independent of
 * Mongoose and another backend (esp-mqtt) can be added behind the same
 * contract and selected in Kconfig.
 *
 * Threading: every function and every event here runs on the Mongoose poll
 * thread, except hq_mqtt_backend_wakeup(), which is the thread-safe way to ask
 * that thread to drain the MQTT command queue.
 *******************************************************************************
 */

#include <stdlib.h>
#include <string.h>

#include "mongoose.h"
#include "mongoose_process.h"
#include "mqtt_backend.h"
#include "osal_bin_sem.h"
#include "osal_log.h"

/** Backend service start timeout (the control connection bootstrap). */
#define HQ_MQTT_BACKEND_START_TIMEOUT_MS 2000

/** One MQTT client connection (session) owned by the backend. */
struct hq_mqtt_backend_session {
	struct mg_connection *nc;
	hq_mqtt_backend_connect_opts_t opts;
	bool abort_requested;
};

/* Event delivery ----------------------------------------------------------- */

static hq_mqtt_backend_event_cb_t backend_event_cb;
static void *backend_event_user;

/* Test seam (functional tests only, never armed in production): lets a test
 * hold SUBACK/UNSUBACK deliveries so it can prove that a blocking operation
 * completes only on its own acknowledgement.  The gate runs on the poll
 * thread and must not block. */
#define BACKEND_HELD_ACKS_MAX 8

typedef struct {
	hq_mqtt_backend_event_t event;
	bool used;
} backend_held_ack_t;

static hq_mqtt_backend_ack_gate_t backend_ack_gate;
static hq_mqtt_backend_ack_gate_t backend_wakeup_gate;
static backend_held_ack_t backend_held_acks[BACKEND_HELD_ACKS_MAX];
static unsigned backend_failing_subscribes;

/* Control (wakeup) connection ---------------------------------------------- */

static struct mg_connection *control_nc;
static unsigned long control_conn_id;
static osal_bin_sem_id_t control_ready_sem;

static void backend_emit(const hq_mqtt_backend_event_t *event)
{
	if (backend_event_cb)
		backend_event_cb(event, backend_event_user);
}

static void backend_emit_simple(hq_mqtt_backend_event_type_t type,
				hq_mqtt_backend_session_t *session)
{
	hq_mqtt_backend_event_t event;

	memset(&event, 0, sizeof(event));
	event.type = type;
	event.session = session;
	backend_emit(&event);
}

/* Test seam: stash a gated event for a later
 * hq_mqtt_backend_test_release_held_acks() call.  A full stash cannot delay
 * delivery, so it emits immediately. */
static void backend_hold_ack(const hq_mqtt_backend_event_t *event)
{
	for (int i = 0; i < BACKEND_HELD_ACKS_MAX; i++) {
		if (!backend_held_acks[i].used) {
			backend_held_acks[i].event = *event;
			backend_held_acks[i].used = true;
			return;
		}
	}
	backend_emit(event);
}

static void backend_deliver_ack(const hq_mqtt_backend_event_t *event)
{
	if (backend_ack_gate != NULL && backend_ack_gate(event))
		backend_hold_ack(event);
	else
		backend_emit(event);
}

/* TLS ---------------------------------------------------------------------- */

static void backend_apply_tls(struct mg_connection *nc,
			      const hq_mqtt_backend_session_t *session)
{
	struct mg_tls_opts tls;

	memset(&tls, 0, sizeof(tls));

	tls.skip_verification = session->opts.tls_skip_verify ? 1 : 0;

	if (!session->opts.tls_skip_verify) {
		if (session->opts.tls_ca_pem != NULL &&
		    session->opts.tls_ca_pem[0] != '\0')
			tls.ca = mg_str(session->opts.tls_ca_pem);
		tls.name = mg_url_host(session->opts.address);
	}
	if (session->opts.tls_client_cert_pem != NULL &&
	    session->opts.tls_client_cert_pem[0] != '\0')
		tls.cert = mg_str(session->opts.tls_client_cert_pem);
	if (session->opts.tls_client_key_pem != NULL &&
	    session->opts.tls_client_key_pem[0] != '\0')
		tls.key = mg_str(session->opts.tls_client_key_pem);

	mg_tls_init(nc, &tls);
}

/* Session event translation ------------------------------------------------ */

static void backend_handle_command_event(hq_mqtt_backend_session_t *session,
					 struct mg_mqtt_message *mm)
{
	hq_mqtt_backend_event_t event;

	switch (mm->cmd) {
	case MQTT_CMD_CONNACK:
		memset(&event, 0, sizeof(event));
		event.session = session;
		event.connack_code = mm->ack;
		event.type = mm->ack == 0 ?
				     HQ_MQTT_BACKEND_EVENT_CONNECTED :
				     HQ_MQTT_BACKEND_EVENT_CONNACK_REJECTED;
		backend_emit(&event);
		break;
	case MQTT_CMD_SUBACK:
		memset(&event, 0, sizeof(event));
		event.type = HQ_MQTT_BACKEND_EVENT_SUBACK;
		event.session = session;
		event.packet_id = mm->id;
		/* One filter per SUBSCRIBE, so its return code is the last byte
		 * of the packet; a packet too short to carry one is a failure. */
		event.suback_code = mm->dgram.len >= 5u ?
					    (uint8_t)mm->dgram.buf[mm->dgram.len -
								   1u] :
					    0x80u;
		backend_deliver_ack(&event);
		break;
	case MQTT_CMD_UNSUBACK:
		memset(&event, 0, sizeof(event));
		event.type = HQ_MQTT_BACKEND_EVENT_UNSUBACK;
		event.session = session;
		event.packet_id = mm->id;
		backend_deliver_ack(&event);
		break;
	case MQTT_CMD_PUBACK:
		memset(&event, 0, sizeof(event));
		event.type = HQ_MQTT_BACKEND_EVENT_PUBACK;
		event.session = session;
		event.packet_id = mm->id;
		backend_emit(&event);
		break;
	default:
		break;
	}
}

static void backend_handle_message(hq_mqtt_backend_session_t *session,
				   struct mg_mqtt_message *mm)
{
	hq_mqtt_backend_event_t event;

	memset(&event, 0, sizeof(event));
	event.type = HQ_MQTT_BACKEND_EVENT_MESSAGE;
	event.session = session;
	event.topic = mm->topic.buf;
	event.topic_len = mm->topic.len;
	event.payload = mm->data.buf;
	event.payload_len = mm->data.len;
	backend_emit(&event);
}

static void backend_session_ev_handler(struct mg_connection *nc, int ev,
				       void *ev_data)
{
	hq_mqtt_backend_session_t *session = nc->fn_data;

	switch (ev) {
	case MG_EV_CONNECT:
		osal_log_info("ev_handler: CONNECT session=%p",
			      (void *)session);
		backend_emit_simple(HQ_MQTT_BACKEND_EVENT_TRANSPORT_OPEN,
				    session);
		if (session == NULL)
			break;
		if (session->abort_requested) {
			nc->is_closing = 1;
			break;
		}
		if (session->opts.address != NULL &&
		    mg_url_is_ssl(session->opts.address))
			backend_apply_tls(nc, session);
		break;

	case MG_EV_MQTT_CMD:
		osal_log_info("ev_handler: MQTT_CMD cmd=%d session=%p",
			      ((struct mg_mqtt_message *)ev_data)->cmd,
			      (void *)session);
		if (session != NULL)
			backend_handle_command_event(
				session, (struct mg_mqtt_message *)ev_data);
		break;

	case MG_EV_MQTT_MSG:
		osal_log_info("ev_handler: MQTT_MSG session=%p",
			      (void *)session);
		if (session != NULL)
			backend_handle_message(
				session, (struct mg_mqtt_message *)ev_data);
		break;

	case MG_EV_CLOSE:
		osal_log_info("ev_handler: CLOSE session=%p", (void *)session);
		nc->fn_data = NULL;
		backend_emit_simple(HQ_MQTT_BACKEND_EVENT_CLOSED, session);
		free(session);
		break;

	case MG_EV_ERROR:
		osal_log_error("ev_handler: ERROR session=%p err=%s",
			       (void *)session, (char *)ev_data);
		backend_emit_simple(HQ_MQTT_BACKEND_EVENT_ERROR, session);
		break;

	default:
		break;
	}
}

/* Control connection ------------------------------------------------------- */

static void backend_control_ev_handler(struct mg_connection *nc, int ev,
				       void *ev_data)
{
	(void)ev_data;
	if (ev == MG_EV_WAKEUP) {
		hq_mqtt_backend_event_t event;

		memset(&event, 0, sizeof(event));
		event.type = HQ_MQTT_BACKEND_EVENT_WAKEUP;
		if (backend_wakeup_gate != NULL &&
		    backend_wakeup_gate(&event))
			backend_hold_ack(&event);
		else
			backend_emit(&event);
	}
}

/* Runs on the poll thread: creating the control connection from here keeps
 * every mg_listen()/mg_wakeup() call on the thread that owns the manager. */
static void backend_bootstrap_poll_cb(struct mg_connection *nc, int ev,
				      void *ev_data)
{
	(void)ev_data;
	if (ev == MG_EV_POLL && control_nc == NULL) {
		control_nc = mg_listen(&mgr, "udp://127.0.0.1:0",
				       backend_control_ev_handler, NULL);
		if (control_nc) {
			control_conn_id = control_nc->id;
			osal_log_info("MQTT control connection id=%lu",
				      control_conn_id);
			(void)osal_bin_sem_give(control_ready_sem);
		}
		/* Remove this temporary listener after first poll */
		nc->is_closing = 1;
	}
}

void hq_mqtt_backend_set_event_handler(hq_mqtt_backend_event_cb_t cb,
				       void *user)
{
	backend_event_cb = cb;
	backend_event_user = user;
}

bool hq_mqtt_backend_start(void)
{
	if (control_nc != NULL)
		return true;

	if (control_ready_sem == NULL &&
	    osal_bin_sem_create(&control_ready_sem, "mqtt_backend_start",
				OSAL_SEM_EMPTY) != OSAL_SUCCESS) {
		osal_log_error("MQTT backend semaphore creation failed");
		return false;
	}

	/* Drain a possibly stale signal from a previous start attempt. */
	while (osal_bin_sem_timed_wait(control_ready_sem, 0) == OSAL_SUCCESS) {
	}

	if (mg_listen(&mgr, "udp://127.0.0.1:0", backend_bootstrap_poll_cb,
		      NULL) == NULL) {
		osal_log_error("MQTT control connection bootstrap failed");
		return false;
	}

	if (osal_bin_sem_timed_wait(control_ready_sem,
				    HQ_MQTT_BACKEND_START_TIMEOUT_MS) !=
	    OSAL_SUCCESS) {
		osal_log_error("MQTT control connection init timeout");
		return false;
	}

	return true;
}

void hq_mqtt_backend_stop(void)
{
	if (control_nc != NULL) {
		control_nc->is_closing = 1;
		control_nc = NULL;
	}
	control_conn_id = 0;
}

void hq_mqtt_backend_wakeup(void)
{
	if (control_conn_id > 0 && control_nc != NULL)
		mg_wakeup(&mgr, control_conn_id, NULL, 0);
}

/* Session operations ------------------------------------------------------- */

hq_mqtt_backend_session_t *
hq_mqtt_backend_connect(const hq_mqtt_backend_connect_opts_t *opts)
{
	hq_mqtt_backend_session_t *session;
	struct mg_mqtt_opts connect_opts;

	if (opts == NULL || opts->address == NULL)
		return NULL;

	session = (hq_mqtt_backend_session_t *)calloc(1u, sizeof(*session));
	if (session == NULL) {
		osal_log_error("MQTT session allocation failed");
		return NULL;
	}
	session->opts = *opts;

	memset(&connect_opts, 0, sizeof(connect_opts));
	connect_opts.user = mg_str(opts->username ? opts->username : "");
	connect_opts.pass = mg_str(opts->password ? opts->password : "");
	connect_opts.client_id = mg_str(opts->client_id ? opts->client_id : "");
	connect_opts.keepalive = opts->keepalive_sec;
	connect_opts.clean = opts->clean_session;

	/* The will is a CONNECT property.  mg_mqtt_login() emits the will
	 * (topic, payload, QoS flags and MQTT_WILL_RETAIN) only when
	 * connect_opts.topic.len > 0, so an unset will leaves the CONNECT packet
	 * byte-identical to a will-less build.  Retain is set only together with
	 * the will: mg_mqtt_login() applies the flag unconditionally. */
	if (opts->will_topic != NULL && opts->will_topic[0] != '\0') {
		connect_opts.topic = mg_str(opts->will_topic);
		connect_opts.message =
			mg_str(opts->will_payload ? opts->will_payload : "");
		connect_opts.qos = (uint8_t)opts->will_qos;
		connect_opts.retain = opts->will_retain;
		osal_log_info("MQTT will topic=%s qos=%d retain=%d",
			      opts->will_topic, opts->will_qos,
			      opts->will_retain ? 1 : 0);
	}

	session->nc = mg_mqtt_connect(&mgr, opts->address, &connect_opts,
				      backend_session_ev_handler, session);
	if (session->nc == NULL) {
		free(session);
		return NULL;
	}

	return session;
}

void hq_mqtt_backend_abort(hq_mqtt_backend_session_t *session)
{
	if (session == NULL)
		return;
	session->abort_requested = true;
	if (session->nc != NULL)
		session->nc->is_closing = 1;
}

void hq_mqtt_backend_disconnect(hq_mqtt_backend_session_t *session)
{
	if (session == NULL)
		return;
	if (session->nc != NULL) {
		mg_mqtt_disconnect(session->nc, NULL);
		/* mg_send() only appends to the send buffer, so the session must be
		 * *drained*, not closed: is_closing would make the next poll drop the
		 * buffered DISCONNECT, and a broker that never receives it treats the
		 * close as unclean and publishes the will.  Mongoose closes the
		 * connection itself once the buffer is flushed (is_draining). */
		session->nc->is_draining = 1;
	}
}

bool hq_mqtt_backend_publish(hq_mqtt_backend_session_t *session,
			     const char *topic, const char *message, int qos,
			     bool retain, uint16_t *packet_id)
{
	struct mg_mqtt_opts opts;
	uint16_t id;

	if (packet_id != NULL)
		*packet_id = 0;

	if (session == NULL || session->nc == NULL || topic == NULL ||
	    message == NULL)
		return false;

	memset(&opts, 0, sizeof(opts));
	opts.qos = (uint8_t)qos;
	opts.topic = mg_str(topic);
	opts.version = 4;
	opts.message = mg_str(message);
	opts.retain = retain;

	id = mg_mqtt_pub(session->nc, &opts);
	/* mg_mqtt_pub() has no failure return either (see
	 * backend_packet_accepted()). */
	if (session->nc->is_closing)
		return false;
	if (packet_id != NULL && qos > 0)
		*packet_id = id;
	return true;
}

/* Mongoose assigns the packet ID internally from the manager counter while
 * building the packet, so the ID it just used is the counter snapshot after
 * the call. */
static uint16_t backend_current_mqtt_id(
	const hq_mqtt_backend_session_t *session)
{
	if (session == NULL || session->nc == NULL ||
	    session->nc->mgr == NULL)
		return 0;
	return session->nc->mgr->mqtt_id;
}

/* mg_mqtt_sub()/mg_mqtt_unsub() have no failure return: an out-of-memory
 * abort is reported by flagging the connection for close (mg_error()), and
 * the packet ID stays unallocated when the fixed header could not be built.
 * A packet was only handed to the transport when the connection survived the
 * call without being flagged. */
static bool backend_packet_accepted(const hq_mqtt_backend_session_t *session,
				    uint16_t before, uint16_t after,
				    uint16_t *packet_id)
{
	if (session->nc->is_closing)
		return false;
	if (packet_id != NULL && after != before)
		*packet_id = after;
	return after != before;
}

bool hq_mqtt_backend_subscribe(hq_mqtt_backend_session_t *session,
			       const char *topic, int qos,
			       uint16_t *packet_id)
{
	struct mg_mqtt_opts opts;
	uint16_t before;
	uint16_t after;

	if (packet_id != NULL)
		*packet_id = 0;
	if (session == NULL || session->nc == NULL || topic == NULL)
		return false;
	if (backend_failing_subscribes > 0u) {
		backend_failing_subscribes--;
		return false;
	}

	memset(&opts, 0, sizeof(opts));
	opts.topic = mg_str(topic);
	opts.qos = (uint8_t)qos;

	before = backend_current_mqtt_id(session);
	mg_mqtt_sub(session->nc, &opts);
	after = backend_current_mqtt_id(session);
	return backend_packet_accepted(session, before, after, packet_id);
}

bool hq_mqtt_backend_unsubscribe(hq_mqtt_backend_session_t *session,
				 const char *topic, uint16_t *packet_id)
{
	struct mg_mqtt_opts opts;
	uint16_t before;
	uint16_t after;

	if (packet_id != NULL)
		*packet_id = 0;
	if (session == NULL || session->nc == NULL || topic == NULL)
		return false;

	memset(&opts, 0, sizeof(opts));
	opts.topic = mg_str(topic);

	before = backend_current_mqtt_id(session);
	mg_mqtt_unsub(session->nc, &opts);
	after = backend_current_mqtt_id(session);
	return backend_packet_accepted(session, before, after, packet_id);
}

bool hq_mqtt_backend_ping(hq_mqtt_backend_session_t *session)
{
	if (session == NULL || session->nc == NULL)
		return false;

	mg_mqtt_ping(session->nc);
	return true;
}

/* Test seam (see the comment at backend_ack_gate). */

void hq_mqtt_backend_test_install_ack_gate(hq_mqtt_backend_ack_gate_t gate)
{
	backend_ack_gate = gate;
}

void hq_mqtt_backend_test_install_wakeup_gate(
	hq_mqtt_backend_ack_gate_t gate)
{
	backend_wakeup_gate = gate;
}

void hq_mqtt_backend_test_fail_subscribes(unsigned count)
{
	backend_failing_subscribes = count;
}

void hq_mqtt_backend_test_release_held_acks(void)
{
	backend_held_ack_t held[BACKEND_HELD_ACKS_MAX];

	memcpy(held, backend_held_acks, sizeof(held));
	memset(backend_held_acks, 0, sizeof(backend_held_acks));
	for (int i = 0; i < BACKEND_HELD_ACKS_MAX; i++) {
		if (held[i].used)
			backend_emit(&held[i].event);
	}
}
