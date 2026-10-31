/**
 * @file osal_sha256.c
 * @brief Internal SHA-256 (FIPS 180-4) implementation of the OSAL OTA path.
 *
 * The OTA slot implementation verifies the checksum of the image it wrote, so
 * it needs a hash core but must stay independent of every connectivity
 * library. This file therefore carries the (small, self-contained) SHA-256
 * core; the HTTP transfer that uses Mongoose lives in src/hq_ota_http.
 */

#include "osal_sha256.h"

#include <string.h>

#define OSAL_SHA256_BLOCK_LEN 64U
#define OSAL_SHA256_WORDS 16U
#define OSAL_SHA256_ROUNDS 64U

static const uint32_t s_osal_sha256_k[OSAL_SHA256_ROUNDS] = {
	0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
	0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
	0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
	0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
	0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
	0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
	0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
	0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
	0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
	0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
	0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
	0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
	0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static const uint32_t s_osal_sha256_initial_state[8] = {
	0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
	0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
};

static uint32_t osal_sha256_rotr(uint32_t value, uint32_t bits)
{
	return (value >> bits) | (value << (32U - bits));
}

static void osal_sha256_transform(osal_sha256_ctx_t *ctx,
				  const uint8_t block[OSAL_SHA256_BLOCK_LEN])
{
	uint32_t w[OSAL_SHA256_ROUNDS];
	uint32_t a = ctx->state[0];
	uint32_t b = ctx->state[1];
	uint32_t c = ctx->state[2];
	uint32_t d = ctx->state[3];
	uint32_t e = ctx->state[4];
	uint32_t f = ctx->state[5];
	uint32_t g = ctx->state[6];
	uint32_t h = ctx->state[7];
	size_t index = 0;

	for (index = 0; index < OSAL_SHA256_WORDS; index++) {
		w[index] = ((uint32_t)block[index * 4U] << 24) |
			   ((uint32_t)block[index * 4U + 1U] << 16) |
			   ((uint32_t)block[index * 4U + 2U] << 8) |
			   ((uint32_t)block[index * 4U + 3U]);
	}
	for (index = OSAL_SHA256_WORDS; index < OSAL_SHA256_ROUNDS; index++) {
		uint32_t s0 = osal_sha256_rotr(w[index - 15U], 7U) ^
			      osal_sha256_rotr(w[index - 15U], 18U) ^
			      (w[index - 15U] >> 3);
		uint32_t s1 = osal_sha256_rotr(w[index - 2U], 17U) ^
			      osal_sha256_rotr(w[index - 2U], 19U) ^
			      (w[index - 2U] >> 10);

		w[index] = w[index - 16U] + s0 + w[index - 7U] + s1;
	}

	for (index = 0; index < OSAL_SHA256_ROUNDS; index++) {
		uint32_t s1 = osal_sha256_rotr(e, 6U) ^
			      osal_sha256_rotr(e, 11U) ^
			      osal_sha256_rotr(e, 25U);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t temp1 =
			h + s1 + ch + s_osal_sha256_k[index] + w[index];
		uint32_t s0 = osal_sha256_rotr(a, 2U) ^
			      osal_sha256_rotr(a, 13U) ^
			      osal_sha256_rotr(a, 22U);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t temp2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + temp1;
		d = c;
		c = b;
		b = a;
		a = temp1 + temp2;
	}

	ctx->state[0] += a;
	ctx->state[1] += b;
	ctx->state[2] += c;
	ctx->state[3] += d;
	ctx->state[4] += e;
	ctx->state[5] += f;
	ctx->state[6] += g;
	ctx->state[7] += h;
}

void osal_sha256_init(osal_sha256_ctx_t *ctx)
{
	if (ctx == NULL) {
		return;
	}

	memset(ctx, 0, sizeof(*ctx));
	memcpy(ctx->state, s_osal_sha256_initial_state, sizeof(ctx->state));
}

void osal_sha256_update(osal_sha256_ctx_t *ctx, const void *data, size_t len)
{
	const uint8_t *input = (const uint8_t *)data;

	if (ctx == NULL || (data == NULL && len > 0)) {
		return;
	}

	ctx->bit_count += (uint64_t)len * 8U;

	while (len > 0) {
		size_t space = OSAL_SHA256_BLOCK_LEN - ctx->block_len;
		size_t take = len < space ? len : space;

		memcpy(ctx->block + ctx->block_len, input, take);
		ctx->block_len += take;
		input += take;
		len -= take;

		if (ctx->block_len == OSAL_SHA256_BLOCK_LEN) {
			osal_sha256_transform(ctx, ctx->block);
			ctx->block_len = 0;
		}
	}
}

void osal_sha256_final(uint8_t digest[OSAL_SHA256_DIGEST_LEN],
		       osal_sha256_ctx_t *ctx)
{
	uint64_t bit_count = 0;
	size_t index = 0;

	if (ctx == NULL || digest == NULL) {
		return;
	}

	bit_count = ctx->bit_count;

	ctx->block[ctx->block_len++] = 0x80U;
	if (ctx->block_len > (OSAL_SHA256_BLOCK_LEN - 8U)) {
		memset(ctx->block + ctx->block_len, 0,
		       OSAL_SHA256_BLOCK_LEN - ctx->block_len);
		osal_sha256_transform(ctx, ctx->block);
		ctx->block_len = 0;
	}
	memset(ctx->block + ctx->block_len, 0,
	       (OSAL_SHA256_BLOCK_LEN - 8U) - ctx->block_len);
	for (index = 0; index < 8U; index++) {
		ctx->block[OSAL_SHA256_BLOCK_LEN - 8U + index] =
			(uint8_t)(bit_count >> (56U - 8U * index));
	}
	osal_sha256_transform(ctx, ctx->block);

	for (index = 0; index < 8U; index++) {
		digest[index * 4U] = (uint8_t)(ctx->state[index] >> 24);
		digest[index * 4U + 1U] = (uint8_t)(ctx->state[index] >> 16);
		digest[index * 4U + 2U] = (uint8_t)(ctx->state[index] >> 8);
		digest[index * 4U + 3U] = (uint8_t)(ctx->state[index]);
	}

	memset(ctx, 0, sizeof(*ctx));
}
