#ifndef OSAL_SHA256_H
#define OSAL_SHA256_H

/**
 * @file osal_sha256.h
 * @brief Internal SHA-256 core used by the OSAL OTA slot implementation.
 *
 * This is an OSAL internal helper, not part of the public OSAL API: it exists
 * so that the OTA slot implementation can verify the checksum of the received
 * image without depending on a networking library. The HTTP transport (and
 * with it Mongoose) lives in the hq_ota_http connectivity component.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OSAL_SHA256_DIGEST_LEN 32U
#define OSAL_SHA256_HEX_LEN (OSAL_SHA256_DIGEST_LEN * 2U)

/** Streaming SHA-256 state. */
typedef struct {
	uint32_t state[8];
	uint64_t bit_count;
	uint8_t block[64];
	size_t block_len;
} osal_sha256_ctx_t;

/** @brief Reset @p ctx to the SHA-256 initial state. */
void osal_sha256_init(osal_sha256_ctx_t *ctx);

/** @brief Feed @p len bytes at @p data into @p ctx. */
void osal_sha256_update(osal_sha256_ctx_t *ctx, const void *data, size_t len);

/**
 * @brief Finish the digest and reset @p ctx.
 * @param[out] digest Receives the 32-byte digest (OSAL_SHA256_DIGEST_LEN).
 */
void osal_sha256_final(uint8_t digest[OSAL_SHA256_DIGEST_LEN],
		       osal_sha256_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* OSAL_SHA256_H */
