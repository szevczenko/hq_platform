/**
 * @file hq_ota_http.c
 * @brief Firmware download over HTTP (Mongoose) into the OSAL OTA slot.
 *
 * The component is the HTTP transport of the OTA feature: it opens an HTTP
 * connection with Mongoose, streams the response body into the OSAL OTA
 * session and completes that session through the public OSAL API. All slot,
 * rollback and boot-confirmation logic stays in OSAL (src/osal), which keeps
 * the core layer free of any connectivity dependency.
 */

#include "hq_ota_http.h"

#include <string.h>

#include "mongoose.h"
#include "osal_log.h"
#include "osal_task.h"

#define HQ_OTA_HTTP_USER_AGENT "hq_ota_http/1.0"
#define HQ_OTA_HTTP_STATUS_OK_LEN 3U

/** State of one in-flight transfer; owned by the stack of the caller. */
typedef struct {
	const hq_ota_http_request_t *request;
	bool headers_done;
	bool done;
	osal_status_t status;
	size_t written;
} hq_ota_http_ctx_t;

static void hq_ota_http_complete(hq_ota_http_ctx_t *ctx, osal_status_t status)
{
	if (ctx->done) {
		return;
	}

	ctx->done = true;
	ctx->status = status;
}

static bool hq_ota_http_is_ok_status(struct mg_str status)
{
	return status.len == HQ_OTA_HTTP_STATUS_OK_LEN && status.buf != NULL &&
	       strncmp(status.buf, "200", HQ_OTA_HTTP_STATUS_OK_LEN) == 0;
}

static void hq_ota_http_send_request(struct mg_connection *nc, const char *url)
{
	struct mg_str host = mg_url_host(url);
	const char *uri = mg_url_uri(url);

	/* HTTP/1.0 keeps the framing simple: the server answers with a body and
	 * closes the connection, so the image is streamed instead of buffered. */
	mg_printf(nc,
		  "GET %s HTTP/1.0\r\n"
		  "Host: %.*s\r\n"
		  "User-Agent: %s\r\n"
		  "Connection: close\r\n"
		  "\r\n",
		  uri == NULL ? "/" : uri, (int)host.len,
		  host.buf == NULL ? "" : host.buf, HQ_OTA_HTTP_USER_AGENT);
}

static void hq_ota_http_feed(hq_ota_http_ctx_t *ctx, struct mg_connection *nc)
{
	osal_status_t status;

	if (nc->recv.len == 0) {
		return;
	}

	status = osal_ota_write((const uint8_t *)nc->recv.buf, nc->recv.len);
	if (status != OSAL_SUCCESS) {
		osal_log_error("[hq_ota_http] Image write failed: %s",
			       osal_get_status_name(status));
		hq_ota_http_complete(ctx, status);
		nc->is_closing = 1;
		return;
	}

	ctx->written += nc->recv.len;
	mg_iobuf_del(&nc->recv, 0, nc->recv.len);

	if (ctx->written >= ctx->request->descriptor.total_size) {
		hq_ota_http_complete(ctx, OSAL_SUCCESS);
		nc->is_closing = 1;
	}
}

/**
 * Try to frame the response head in @c nc->recv.
 *
 * @return true when the header block was complete and consumed (or when a
 *         terminal error has been recorded in @c ctx); false while the header
 *         block is still incomplete, in which case the caller must not touch
 *         the buffered bytes: they are part of the response head, not image
 *         data.
 */
static bool hq_ota_http_parse_headers(hq_ota_http_ctx_t *ctx,
				      struct mg_connection *nc)
{
	struct mg_http_message message;
	int head_len = mg_http_parse((const char *)nc->recv.buf, nc->recv.len,
				     &message);

	if (head_len == 0) {
		return false; /* Headers still incomplete. */
	}
	if (head_len < 0 || !hq_ota_http_is_ok_status(message.uri)) {
		osal_log_error(
			"[hq_ota_http] Firmware request was not answered "
			"with HTTP 200");
		hq_ota_http_complete(ctx, OSAL_ERROR);
		nc->is_closing = 1;
		return true;
	}
	if (mg_http_get_header(&message, "Transfer-Encoding") != NULL) {
		osal_log_error(
			"[hq_ota_http] Chunked responses are not supported");
		hq_ota_http_complete(ctx, OSAL_ERR_OPERATION_NOT_SUPPORTED);
		nc->is_closing = 1;
		return true;
	}

	ctx->headers_done = true;
	mg_iobuf_del(&nc->recv, 0, (size_t)head_len);
	return true;
}

static void hq_ota_http_fn(struct mg_connection *nc, int ev, void *ev_data)
{
	hq_ota_http_ctx_t *ctx = (hq_ota_http_ctx_t *)nc->fn_data;

	switch (ev) {
	case MG_EV_CONNECT: {
		int *error = (int *)ev_data;

		if (error != NULL && *error != 0) {
			osal_log_error("[hq_ota_http] Connection failed: %d",
				       *error);
			hq_ota_http_complete(ctx, OSAL_ERR_STREAM_DISCONNECTED);
			nc->is_closing = 1;
			return;
		}
		hq_ota_http_send_request(nc, ctx->request->url);
		return;
	}
	case MG_EV_READ:
		if (ctx->done) {
			return;
		}
		if (!ctx->headers_done) {
			if (!hq_ota_http_parse_headers(ctx, nc)) {
				/* Header block still incomplete: the buffered
				 * bytes are response head, not image data. */
				return;
			}
			if (ctx->done) {
				return;
			}
		}
		hq_ota_http_feed(ctx, nc);
		return;
	case MG_EV_ERROR:
		if (ctx->done) {
			return;
		}
		osal_log_error("[hq_ota_http] Connection error: %s",
			       ev_data == NULL ? "(unknown)" :
						 (const char *)ev_data);
		hq_ota_http_complete(ctx, OSAL_ERR_STREAM_DISCONNECTED);
		return;
	case MG_EV_CLOSE:
		if (ctx->done) {
			return;
		}
		if (!ctx->headers_done ||
		    ctx->written != ctx->request->descriptor.total_size) {
			osal_log_error(
				"[hq_ota_http] Transfer ended after %zu of "
				"%zu bytes",
				ctx->written,
				ctx->request->descriptor.total_size);
			hq_ota_http_complete(ctx, OSAL_ERR_STREAM_DISCONNECTED);
			return;
		}
		hq_ota_http_complete(ctx, OSAL_SUCCESS);
		return;
	default:
		return;
	}
}

osal_status_t hq_ota_http_download(const hq_ota_http_request_t *request)
{
	hq_ota_http_ctx_t ctx;
	struct mg_mgr mgr;
	struct mg_connection *nc;
	osal_status_t status;
	uint32_t timeout_ms;
	uint32_t start_ms;

	if (request == NULL) {
		return OSAL_INVALID_POINTER;
	}
	if (request->url == NULL || request->descriptor.checksum == NULL) {
		return OSAL_INVALID_POINTER;
	}
	if (request->url[0] == '\0') {
		return OSAL_ERR_INVALID_ARGUMENT;
	}
	/* Only plain HTTP is supported: the transport never brings up TLS, so an
	 * "https://" URL would silently go out in cleartext and fail later with a
	 * generic disconnect. Reject it up front instead. */
	if (strncmp(request->url, "http://", 7U) != 0) {
		return OSAL_ERR_OPERATION_NOT_SUPPORTED;
	}

	status = osal_ota_begin(&request->descriptor);
	if (status != OSAL_SUCCESS) {
		osal_log_error("[hq_ota_http] OTA session rejected: %s",
			       osal_get_status_name(status));
		return status;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.request = request;
	ctx.status = OSAL_ERR_STREAM_DISCONNECTED;

	mg_mgr_init(&mgr);
	/* A raw connection, not mg_http_connect(): the HTTP client handler of
	 * Mongoose buffers a whole HTTP message before delivering it, while an
	 * OTA image must be streamed into the OSAL slot chunk by chunk. The
	 * response is therefore framed here (see hq_ota_http_parse_headers). */
	nc = mg_connect(&mgr, request->url, hq_ota_http_fn, &ctx);
	if (nc == NULL) {
		osal_log_error("[hq_ota_http] Cannot open %s", request->url);
		mg_mgr_free(&mgr);
		(void)osal_ota_abort();
		return OSAL_ERR_INVALID_ARGUMENT;
	}

	timeout_ms = request->timeout_ms != 0 ? request->timeout_ms :
						HQ_OTA_HTTP_DEFAULT_TIMEOUT_MS;
	start_ms = osal_task_get_time_ms();
	while (!ctx.done) {
		if ((uint32_t)(osal_task_get_time_ms() - start_ms) >=
		    timeout_ms) {
			osal_log_error("[hq_ota_http] Transfer timed out after "
				       "%u ms",
				       (unsigned)timeout_ms);
			hq_ota_http_complete(&ctx, OSAL_ERROR_TIMEOUT);
			break;
		}
		mg_mgr_poll(&mgr, HQ_OTA_HTTP_POLL_INTERVAL_MS);
	}
	mg_mgr_free(&mgr);

	if (ctx.status != OSAL_SUCCESS) {
		(void)osal_ota_abort();
		return ctx.status;
	}

	status = osal_ota_verify();
	if (status != OSAL_SUCCESS) {
		osal_log_error("[hq_ota_http] Image verification failed: %s",
			       osal_get_status_name(status));
		(void)osal_ota_abort();
		return status;
	}

	return osal_ota_finish_ex(request->apply_update, request->restart);
}
