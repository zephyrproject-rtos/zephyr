/*
 * Copyright (c) 2022 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcx_sha

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/crypto/crypto.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(sha_npcx, CONFIG_CRYPTO_LOG_LEVEL);

#include "soc_ncl.h"

#define NPCX_HASH_CAPS_SUPPORT   (CAP_SEPARATE_IO_BUFS | CAP_SYNC_OPS)
#define NPCX_SHA256_HANDLE_SIZE  DT_INST_PROP(0, context_buffer_size)
#define NPCX_SHA_MAX_SESSION     1
#define NPCX_SHA_MAX_BLOCK_SIZE  128U
#define NPCX_SHA_MAX_DIGEST_SIZE 64U
#define NPCX_SHA_STAGING_SIZE    CONFIG_CRYPTO_NPCX_SHA_STAGING_SIZE
BUILD_ASSERT((NPCX_SHA_STAGING_SIZE % NPCX_SHA_MAX_BLOCK_SIZE) == 0,
	     "CONFIG_CRYPTO_NPCX_SHA_STAGING_SIZE must be a multiple of 128");

/* The following table holds the function pointer for each SHA API in NPCX ROM. */
struct npcx_ncl_sha {
	/* Get the SHA context size required by SHA APIs. */
	uint32_t (*get_context_size)(void);
	/* Initial SHA context. */
	enum ncl_status (*init_context)(void *ctx);
	/* Finalize SHA context. */
	enum ncl_status (*finalize_context)(void *ctx);
	/* Initiate the SHA hardware module and setups needed parameters. */
	enum ncl_status (*init)(void *ctx);
	/*
	 * Prepare the context buffer for a SHA calculation -  by loading the
	 * initial SHA-256/384/512 parameters.
	 */
	enum ncl_status (*start)(void *ctx, enum ncl_sha_type type);
	/*
	 * Updates the SHA calculation with the additional data. When the
	 * function returns, the hardware and memory buffer shall be ready to
	 * accept new data * buffers for SHA calculation and changes to the data
	 * in data buffer should no longer effect the SHA calculation.
	 */
	enum ncl_status (*update)(void *ctx, const uint8_t *data, uint32_t Len);
	/* Return the SHA result (digest.) */
	enum ncl_status (*finish)(void *ctx, uint8_t *hashDigest);
	/* Perform a complete SHA calculation */
	enum ncl_status (*calc)(void *ctx, enum ncl_sha_type type, const uint8_t *data,
				uint32_t Len, uint8_t *hashDigest);
	/* Power on/off the SHA module. */
	enum ncl_status (*power)(void *ctx, uint8_t enable);
	/* Reset the SHA hardware and terminate any in-progress operations. */
	enum ncl_status (*reset)(void *ctx);
};

/* The start address of the SHA API table. */
#define NPCX_NCL_SHA ((const struct npcx_ncl_sha *)DT_INST_REG_ADDR(0))

struct npcx_sha_context {
	uint8_t handle[NPCX_SHA256_HANDLE_SIZE];
} __aligned(4);

struct npcx_sha_session {
	struct npcx_sha_context npcx_sha_ctx;
	/*
	 * The ROM reads input and writes the digest with word accesses, which
	 * fault on unaligned addresses when CONFIG_TRAP_UNALIGNED_ACCESS=y.
	 * Input is handed to the ROM only in whole blocks, so the ROM never
	 * keeps a partial block whose completion would leave its read pointer
	 * unaligned; the bytes of an incomplete block wait here until it fills
	 * up or the hash is finished. Grouping small updates into whole blocks
	 * also reduces the number of ROM calls.
	 */
	uint8_t block[NPCX_SHA_STAGING_SIZE] __aligned(4);
	size_t block_len;
	enum hash_algo algo;
	bool in_use;
};

struct npcx_sha_session npcx_sessions[NPCX_SHA_MAX_SESSION];

/* Serializes the allocation and the release of the session slots above. */
static K_MUTEX_DEFINE(npcx_sessions_lock);

static int npcx_get_unused_session_index(void)
{
	int i;

	k_mutex_lock(&npcx_sessions_lock, K_FOREVER);

	for (i = 0; i < NPCX_SHA_MAX_SESSION; i++) {
		if (!npcx_sessions[i].in_use) {
			npcx_sessions[i].in_use = true;
			k_mutex_unlock(&npcx_sessions_lock);
			return i;
		}
	}

	k_mutex_unlock(&npcx_sessions_lock);

	return -1;
}

/*
 * The ROM accesses caller memory with word LDR/STR, which the core performs
 * on unaligned addresses unless the unaligned access trap is enabled. In that
 * case an unaligned buffer must be staged through aligned memory.
 */
static inline bool npcx_sha_buf_needs_alignment(const void *buf)
{
	return IS_ENABLED(CONFIG_TRAP_UNALIGNED_ACCESS) && !IS_ALIGNED(buf, sizeof(uint32_t));
}

/*
 * Byte copy for caller memory that may be unaligned. A library memcpy() may use
 * unaligned word accesses, which fault with CONFIG_TRAP_UNALIGNED_ACCESS=y; the
 * barrier keeps the compiler from turning the loop back into a memcpy() call or
 * merging the byte accesses.
 */
static void npcx_sha_copy_bytes(uint8_t *dst, const uint8_t *src, size_t len)
{
	if (len == 0U) {
		return;
	}

	do {
		*dst = *src;
		dst++;
		src++;
		compiler_barrier();
	} while (--len != 0U);
}

/*
 * Copy len bytes from src, which is not 4-byte aligned, to the 4-byte-aligned
 * dst, where len is a multiple of 4 and at least 8. The inner words are built
 * from two aligned source words each (little-endian), so the copy makes no
 * unaligned access and reads nothing outside src[0..len).
 */
static __noinline void npcx_sha_copy_unaligned(uint8_t *dst, const uint8_t *src, size_t len)
{
	uint32_t k = (uintptr_t)src & 3U;
	uint32_t lsh = 8U * k;
	uint32_t rsh = 32U - lsh;
	const uint32_t *s = (const uint32_t *)(src + (4U - k));
	uint32_t *d = (uint32_t *)dst;
	size_t words = len / 4U;
	uint32_t head = 0U;
	uint32_t tail = 0U;
	uint32_t prev;
	size_t i;

	npcx_sha_copy_bytes((uint8_t *)&head, src, 4U - k);
	npcx_sha_copy_bytes((uint8_t *)&tail, &src[len - k], k);

	prev = s[0];
	d[0] = head | (prev << rsh);

	/* Four words per iteration to spread the loop overhead. */
	for (i = 1U; (i + 4U) <= (words - 1U); i += 4U) {
		uint32_t n0 = s[i];
		uint32_t n1 = s[i + 1U];
		uint32_t n2 = s[i + 2U];
		uint32_t n3 = s[i + 3U];

		d[i] = (prev >> lsh) | (n0 << rsh);
		d[i + 1U] = (n0 >> lsh) | (n1 << rsh);
		d[i + 2U] = (n1 >> lsh) | (n2 << rsh);
		d[i + 3U] = (n2 >> lsh) | (n3 << rsh);
		prev = n3;
	}
	for (; i < (words - 1U); i++) {
		uint32_t next = s[i];

		d[i] = (prev >> lsh) | (next << rsh);
		prev = next;
	}
	d[words - 1U] = (prev >> lsh) | (tail << rsh);
}

static enum ncl_status npcx_sha_feed(struct npcx_sha_session *npcx_session, const uint8_t *data,
				     size_t len, size_t block_size)
{
	void *handle = npcx_session->npcx_sha_ctx.handle;
	enum ncl_status ret;
	size_t n;

	if (npcx_session->block_len != 0U) {
		n = MIN(len, block_size - npcx_session->block_len);
		npcx_sha_copy_bytes(&npcx_session->block[npcx_session->block_len], data, n);
		npcx_session->block_len += n;
		data += n;
		len -= n;

		if (npcx_session->block_len < block_size) {
			return NCL_STATUS_OK;
		}

		ret = NPCX_NCL_SHA->update(handle, npcx_session->block, block_size);
		if (ret != NCL_STATUS_OK) {
			return ret;
		}
		npcx_session->block_len = 0U;
	}

	/* SHA block sizes are powers of two. */
	n = len & ~(block_size - 1U);
	if ((n != 0U) && !npcx_sha_buf_needs_alignment(data)) {
		ret = NPCX_NCL_SHA->update(handle, data, n);
		if (ret != NCL_STATUS_OK) {
			return ret;
		}
		data += n;
		len -= n;
	}

	/*
	 * Whole blocks left here are unaligned with the trap enabled. Copy as
	 * many as fit per ROM call to limit the call overhead.
	 */
	while (len >= block_size) {
		n = MIN(len, sizeof(npcx_session->block)) & ~(block_size - 1U);
		npcx_sha_copy_unaligned(npcx_session->block, data, n);
		ret = NPCX_NCL_SHA->update(handle, npcx_session->block, n);
		if (ret != NCL_STATUS_OK) {
			return ret;
		}
		data += n;
		len -= n;
	}

	if (len != 0U) {
		npcx_sha_copy_bytes(npcx_session->block, data, len);
	}
	npcx_session->block_len = len;

	return NCL_STATUS_OK;
}

static int npcx_sha_compute(struct hash_ctx *ctx, struct hash_pkt *pkt, bool finish)
{
	enum ncl_status ret;
	struct npcx_sha_session *npcx_session = ctx->drv_sessn_state;
	struct npcx_sha_context *npcx_ctx = &npcx_session->npcx_sha_ctx;
	enum ncl_sha_type sha_type;
	size_t block_size;
	size_t digest_size;

	switch (npcx_session->algo) {
	case CRYPTO_HASH_ALGO_SHA256:
		sha_type = NCL_SHA_TYPE_2_256;
		block_size = 64U;
		digest_size = 32U;
		break;
	case CRYPTO_HASH_ALGO_SHA384:
		sha_type = NCL_SHA_TYPE_2_384;
		block_size = 128U;
		digest_size = 48U;
		break;
	case CRYPTO_HASH_ALGO_SHA512:
		sha_type = NCL_SHA_TYPE_2_512;
		block_size = 128U;
		digest_size = 64U;
		break;
	default:
		LOG_ERR("Unexpected algo: %d", npcx_session->algo);
		return -ENOTSUP;
	}

	if (!ctx->started) {
		ret = NPCX_NCL_SHA->start(npcx_ctx->handle, sha_type);
		if (ret != NCL_STATUS_OK) {
			LOG_ERR("Could not compute the hash, err:%d", ret);
			return -EINVAL;
		}
		npcx_session->block_len = 0U;
		ctx->started = true;
	}

	if (pkt->in_len != 0) {
		ret = npcx_sha_feed(npcx_session, pkt->in_buf, pkt->in_len, block_size);
		if (ret != NCL_STATUS_OK) {
			LOG_ERR("Could not update the hash, err:%d", ret);
			ctx->started = false;
			return -EINVAL;
		}
	}

	if (finish) {
		uint8_t digest[NPCX_SHA_MAX_DIGEST_SIZE] __aligned(4);

		ctx->started = false;

		if (npcx_session->block_len != 0U) {
			ret = NPCX_NCL_SHA->update(npcx_ctx->handle, npcx_session->block,
						   npcx_session->block_len);
			npcx_session->block_len = 0U;
			if (ret != NCL_STATUS_OK) {
				LOG_ERR("Could not update the hash, err:%d", ret);
				return -EINVAL;
			}
		}

		if (npcx_sha_buf_needs_alignment(pkt->out_buf)) {
			ret = NPCX_NCL_SHA->finish(npcx_ctx->handle, digest);
			if (ret == NCL_STATUS_OK) {
				npcx_sha_copy_bytes(pkt->out_buf, digest, digest_size);
			}
		} else {
			ret = NPCX_NCL_SHA->finish(npcx_ctx->handle, pkt->out_buf);
		}
		if (ret != NCL_STATUS_OK) {
			LOG_ERR("Could not compute the hash, err:%d", ret);
			return -EINVAL;
		}
	}

	return 0;
}

static int npcx_hash_session_setup(const struct device *dev, struct hash_ctx *ctx,
				   enum hash_algo algo)
{
	int ctx_idx;
	struct npcx_sha_context *npcx_ctx;

	if (ctx->flags & ~(NPCX_HASH_CAPS_SUPPORT)) {
		LOG_ERR("Unsupported flag");
		return -ENOTSUP;
	}

	if ((algo != CRYPTO_HASH_ALGO_SHA256) && (algo != CRYPTO_HASH_ALGO_SHA384) &&
	    (algo != CRYPTO_HASH_ALGO_SHA512)) {
		LOG_ERR("Unsupported algo: %d", algo);
		return -ENOTSUP;
	}

	ctx_idx = npcx_get_unused_session_index();
	if (ctx_idx < 0) {
		LOG_ERR("No free session for now");
		return -ENOSPC;
	}

	npcx_sessions[ctx_idx].algo = algo;

	ctx->drv_sessn_state = &npcx_sessions[ctx_idx];
	ctx->started = false;
	ctx->hash_hndlr = npcx_sha_compute;

	npcx_ctx = &npcx_sessions[ctx_idx].npcx_sha_ctx;
	NPCX_NCL_SHA->init_context(npcx_ctx->handle);
	NPCX_NCL_SHA->power(npcx_ctx->handle, 1);
	NPCX_NCL_SHA->init(npcx_ctx->handle);
	NPCX_NCL_SHA->reset(npcx_ctx->handle);

	return 0;
}

static int npcx_hash_session_free(const struct device *dev, struct hash_ctx *ctx)
{
	struct npcx_sha_session *npcx_session = ctx->drv_sessn_state;
	struct npcx_sha_context *npcx_ctx = &npcx_session->npcx_sha_ctx;

	NPCX_NCL_SHA->reset(npcx_ctx->handle);
	NPCX_NCL_SHA->power(npcx_ctx->handle, 0);
	NPCX_NCL_SHA->finalize_context(npcx_ctx->handle);

	k_mutex_lock(&npcx_sessions_lock, K_FOREVER);
	npcx_session->in_use = false;
	k_mutex_unlock(&npcx_sessions_lock);

	return 0;
}

static int npcx_query_caps(const struct device *dev)
{
	return NPCX_HASH_CAPS_SUPPORT;
}

static int npcx_hash_init(const struct device *dev)
{
	uint32_t handle_size_required;

	handle_size_required = NPCX_NCL_SHA->get_context_size();
	if (handle_size_required != NPCX_SHA256_HANDLE_SIZE) {
		LOG_ERR("Pre-alloc buf size doesn't match required buf size (%d)",
			handle_size_required);
		return -ENOSR;
	}

	return 0;
}

static DEVICE_API(crypto, npcx_crypto_api) = {
	.hash_begin_session = npcx_hash_session_setup,
	.hash_free_session = npcx_hash_session_free,
	.query_hw_caps = npcx_query_caps,
};

DEVICE_DT_INST_DEFINE(0, npcx_hash_init, NULL, NULL, NULL, POST_KERNEL, CONFIG_CRYPTO_INIT_PRIORITY,
		      &npcx_crypto_api);
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "only one 'nuvoton,npcx-sha' compatible node can be supported");
