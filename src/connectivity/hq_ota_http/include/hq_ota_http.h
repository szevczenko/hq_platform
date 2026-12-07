#ifndef HQ_OTA_HTTP_H
#define HQ_OTA_HTTP_H

/**
 * @file hq_ota_http.h
 * @brief Firmware download over HTTP for the OSAL OTA slot.
 *
 * This is the connectivity side of the OTA feature: it owns the HTTP
 * transport (Mongoose) and streams the received image into the OSAL OTA slot,
 * which keeps the slot API, the image write path, rollback and boot
 * confirmation (osal_ota.h). OSAL itself carries no Mongoose — and therefore
 * no networking — dependency, so it is usable in an image without any
 * connectivity component.
 *
 * Only plain HTTP is supported: the transport never brings up TLS, so the URL
 * must start with "http://". Any other scheme (notably "https://") is rejected
 * with OSAL_ERR_OPERATION_NOT_SUPPORTED.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "osal_error.h"
#include "osal_ota.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Default time budget of one transfer. */
#define HQ_OTA_HTTP_DEFAULT_TIMEOUT_MS 60000u

/** Event-loop period of the transfer loop. */
#define HQ_OTA_HTTP_POLL_INTERVAL_MS 10u

/**
 * @brief One firmware download over HTTP.
 *
 * @c descriptor is the OSAL OTA descriptor: the title, version, checksum
 * algorithm ("SHA256"), checksum (hex digest) and total image size the caller
 * would otherwise hand to osal_ota_begin(). hq_ota_http supplies only the
 * transport.
 */
typedef struct {
	/** Image URL, for example "http://192.168.1.10/firmware.bin". */
	const char *url;
	/** Image identity and integrity metadata consumed by OSAL. */
	osal_ota_descriptor_t descriptor;
	/** Boot the downloaded image once it has been verified. */
	bool apply_update;
	/** Restart immediately after the image became the next boot slot. */
	bool restart;
	/** Transfer time budget; 0 selects HQ_OTA_HTTP_DEFAULT_TIMEOUT_MS. */
	uint32_t timeout_ms;
} hq_ota_http_request_t;

/**
 * @brief Download a firmware image over HTTP into the OSAL OTA slot.
 *
 * Blocking: the calling task owns the transfer and its event loop for the
 * duration of the call. The response body is streamed into osal_ota_write(),
 * so the image is never held in RAM as a whole; descriptor.total_size bounds
 * the transfer and osal_ota_verify() checks the SHA256 checksum after the last
 * byte. On success the OTA session is completed exactly like a local update
 * (osal_ota_finish_ex(request->apply_update, request->restart)); on any
 * failure the session is aborted and the current boot slot stays untouched.
 *
 * @param[in] request Download request; read by value, must not be NULL.
 * @return OSAL_SUCCESS, or the status of the failing step
 *         (OSAL_INVALID_POINTER, OSAL_ERR_INVALID_ARGUMENT, the
 *         osal_ota_begin()/osal_ota_write()/osal_ota_verify() status,
 *         OSAL_ERR_OPERATION_NOT_SUPPORTED for a non-"http://" URL or a
 *         chunked response, OSAL_ERROR_TIMEOUT or
 *         OSAL_ERR_STREAM_DISCONNECTED).
 */
osal_status_t hq_ota_http_download(const hq_ota_http_request_t *request);

#ifdef __cplusplus
}
#endif

#endif /* HQ_OTA_HTTP_H */
