/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_hash

#include <errno.h>
#include <string.h>

#include <zephyr/crypto/crypto.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <bao1x_sce.h>

LOG_MODULE_REGISTER(crypto_bao1x_hash, CONFIG_CRYPTO_LOG_LEVEL);

/* Global registers of the engine */
#define SCE_SUBCLKEN      0x04
#define SCE_SUBCLKEN_HASH BIT(3)

/* Registers of the hash block */
#define HASH_CRFUNC    0x00
#define HASH_AR        0x04
#define HASH_FR        0x0c
#define HASH_OPT1      0x10
#define HASH_OPT2      0x14
#define HASH_OPT3      0x18
#define HASH_SEGPTR(n) (0x20 + 4 * (n))

#define HASH_CRFUNC_SHA256 0x00U
#define HASH_CRFUNC_SHA512 0x01U
#define HASH_CRFUNC_INIT   0xffU

#define HASH_AR_START 0x5aU

#define HASH_FR_MFSM_DONE BIT(0)
#define HASH_FR_ALL       GENMASK(6, 0)

/* Start from the initial value of the algorithm, not from the state in the HOUT segment */
#define HASH_OPT2_IFSTART BIT(2)

/* Seven pointers into the segments, and the one that all results are written at */
#define HASH_SEGPTR_COUNT 8

/*
 * The segments of the block in the RAM of the engine. The INIT function copies the
 * constants of the algorithms from the start of the RAM, across the segments.
 */
#define HASH_SEG_INIT 0x000
#define HASH_SEG_MSG  0x400
#define HASH_SEG_HOUT 0x600
#define HASH_MSG_SIZE 0x200

#define HASH_TIMEOUT_US 10000U

#define HASH_MAX_BLOCK_SIZE  128U
#define HASH_MAX_STATE_WORDS 16U

/* What the algorithms differ in */
struct crypto_bao1x_hash_algo {
	/* The function of the block */
	uint8_t func;
	/* Bytes of a block, of the state, of the digest and of the length in the padding */
	uint8_t block_size;
	uint8_t state_size;
	uint8_t digest_size;
	uint8_t length_size;
	/* The initial value, for the algorithms whose initial value the block does not have */
	const uint32_t *initial;
};

struct crypto_bao1x_hash_session {
	bool in_use;
	/* The block has hashed for this session, so state holds what it reached */
	bool started;
	const struct crypto_bao1x_hash_algo *algo;
	uint64_t total;
	uint32_t state[HASH_MAX_STATE_WORDS];
	uint8_t fill;
	uint8_t buf[HASH_MAX_BLOCK_SIZE];
};

struct crypto_bao1x_hash_config {
	DEVICE_MMIO_NAMED_ROM(hash);
	DEVICE_MMIO_NAMED_ROM(ctrl);
	DEVICE_MMIO_NAMED_ROM(ram);
};

struct crypto_bao1x_hash_data {
	DEVICE_MMIO_NAMED_RAM(hash);
	DEVICE_MMIO_NAMED_RAM(ctrl);
	DEVICE_MMIO_NAMED_RAM(ram);
	struct k_mutex lock;
	struct crypto_bao1x_hash_session sessions[CONFIG_CRYPTO_BAO1X_HASH_MAX_SESSION];
};

#define DEV_CFG(dev)  ((const struct crypto_bao1x_hash_config *)(dev)->config)
#define DEV_DATA(dev) ((struct crypto_bao1x_hash_data *)(dev)->data)

static int crypto_bao1x_hash_run(const struct device *dev, uint32_t func, uint32_t count,
				 uint32_t opt2)
{
	const mm_reg_t hash = DEVICE_MMIO_NAMED_GET(dev, hash);

	sys_write32(count, hash + HASH_OPT1);
	sys_write32(opt2, hash + HASH_OPT2);
	sys_write32(0, hash + HASH_OPT3);
	sys_write32(func, hash + HASH_CRFUNC);
	sys_write32(HASH_FR_ALL, hash + HASH_FR);
	sys_write32(HASH_AR_START, hash + HASH_AR);

	if (!WAIT_FOR((sys_read32(hash + HASH_FR) & HASH_FR_MFSM_DONE) != 0U, HASH_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_ERR("function 0x%x did not finish", func);
		return -EIO;
	}

	sys_write32(HASH_FR_ALL, hash + HASH_FR);

	return 0;
}

/*
 * Hashes whole blocks into the state of a session. Between two starts the block keeps the
 * state in the HOUT segment, where it is put back from the session, so that sessions can
 * take turns. The block takes the bytes of a message as big endian words.
 */
static int crypto_bao1x_hash_blocks(const struct device *dev,
				    struct crypto_bao1x_hash_session *session, const uint8_t *in,
				    size_t blocks)
{
	struct crypto_bao1x_hash_data *data = dev->data;
	const struct crypto_bao1x_hash_algo *algo = session->algo;
	const mm_reg_t ram = DEVICE_MMIO_NAMED_GET(dev, ram);
	const size_t words = algo->state_size / sizeof(uint32_t);
	int ret = 0;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	bao1x_sce_lock();

	while (blocks > 0U) {
		const size_t count = MIN(blocks, HASH_MSG_SIZE / algo->block_size);
		const size_t len = count * algo->block_size;

		for (size_t i = 0; i < len; i += sizeof(uint32_t)) {
			sys_write32(sys_get_be32(&in[i]), ram + HASH_SEG_MSG + i);
		}

		if (session->started) {
			for (size_t i = 0; i < words; i++) {
				sys_write32(session->state[i],
					    ram + HASH_SEG_HOUT + i * sizeof(uint32_t));
			}
		}

		ret = crypto_bao1x_hash_run(dev, algo->func, count - 1U,
					    session->started ? 0U : HASH_OPT2_IFSTART);
		if (ret != 0) {
			break;
		}

		for (size_t i = 0; i < words; i++) {
			session->state[i] = sys_read32(ram + HASH_SEG_HOUT + i * sizeof(uint32_t));
		}
		session->started = true;

		in += len;
		blocks -= count;
	}

	bao1x_sce_unlock();
	k_mutex_unlock(&data->lock);

	return ret;
}

static void crypto_bao1x_hash_reset(struct crypto_bao1x_hash_session *session)
{
	const struct crypto_bao1x_hash_algo *algo = session->algo;

	session->total = 0;
	session->fill = 0;
	session->started = false;

	/* An initial value that the block does not have is a state to continue from */
	if (algo->initial != NULL) {
		memcpy(session->state, algo->initial, algo->state_size);
		session->started = true;
	}
}

static int crypto_bao1x_hash_update(const struct device *dev,
				    struct crypto_bao1x_hash_session *session, const uint8_t *in,
				    size_t len)
{
	const size_t block_size = session->algo->block_size;
	int ret;

	session->total += len;

	if (session->fill > 0U) {
		const size_t count = MIN(len, block_size - session->fill);

		memcpy(&session->buf[session->fill], in, count);
		session->fill += count;
		in += count;
		len -= count;

		if (session->fill < block_size) {
			return 0;
		}

		ret = crypto_bao1x_hash_blocks(dev, session, session->buf, 1);
		if (ret != 0) {
			return ret;
		}
		session->fill = 0;
	}

	if (len >= block_size) {
		const size_t blocks = len / block_size;

		ret = crypto_bao1x_hash_blocks(dev, session, in, blocks);
		if (ret != 0) {
			return ret;
		}
		in += blocks * block_size;
		len -= blocks * block_size;
	}

	if (len > 0U) {
		memcpy(session->buf, in, len);
		session->fill = len;
	}

	return 0;
}

/* The block does not pad: adds the padding of SHA-2 and hashes the last block or two */
static int crypto_bao1x_hash_finish(const struct device *dev,
				    struct crypto_bao1x_hash_session *session, uint8_t *digest)
{
	const struct crypto_bao1x_hash_algo *algo = session->algo;
	const size_t block_size = algo->block_size;
	uint8_t state[HASH_MAX_STATE_WORDS * sizeof(uint32_t)];
	int ret;

	session->buf[session->fill++] = 0x80;

	if (session->fill > block_size - algo->length_size) {
		memset(&session->buf[session->fill], 0, block_size - session->fill);
		ret = crypto_bao1x_hash_blocks(dev, session, session->buf, 1);
		if (ret != 0) {
			return ret;
		}
		session->fill = 0;
	}

	/* The length in bits, of which this driver counts 64 */
	memset(&session->buf[session->fill], 0, block_size - session->fill);
	sys_put_be64(session->total * BITS_PER_BYTE, &session->buf[block_size - sizeof(uint64_t)]);
	if (algo->length_size > sizeof(uint64_t)) {
		session->buf[block_size - sizeof(uint64_t) - 1U] = (uint8_t)(session->total >> 61);
	}

	ret = crypto_bao1x_hash_blocks(dev, session, session->buf, 1);
	if (ret != 0) {
		return ret;
	}

	for (size_t i = 0; i < algo->state_size / sizeof(uint32_t); i++) {
		sys_put_be32(session->state[i], &state[i * sizeof(uint32_t)]);
	}
	memcpy(digest, state, algo->digest_size);

	return 0;
}

static int crypto_bao1x_hash_handler(struct hash_ctx *ctx, struct hash_pkt *pkt, bool finish)
{
	struct crypto_bao1x_hash_session *session = ctx->drv_sessn_state;
	int ret = 0;

	if (pkt->in_len > 0U) {
		if (pkt->in_buf == NULL) {
			return -EINVAL;
		}
		ret = crypto_bao1x_hash_update(ctx->device, session, pkt->in_buf, pkt->in_len);
	}

	if (ret == 0 && finish) {
		if (pkt->out_buf == NULL) {
			return -EINVAL;
		}
		ret = crypto_bao1x_hash_finish(ctx->device, session, pkt->out_buf);
	}

	/* After a digest or a failure the session starts a new message */
	if (ret != 0 || finish) {
		crypto_bao1x_hash_reset(session);
		ctx->started = false;
	} else {
		ctx->started = true;
	}

	return ret;
}

static int crypto_bao1x_hash_query_caps(const struct device *dev)
{
	ARG_UNUSED(dev);

	return CAP_SEPARATE_IO_BUFS | CAP_SYNC_OPS;
}

static int crypto_bao1x_hash_begin_session(const struct device *dev, struct hash_ctx *ctx,
					   enum hash_algo algo)
{
	/* FIPS 180-4, 5.3.2 and 5.3.4 */
	static const uint32_t sha224_initial[] = {
		0xc1059ed8U, 0x367cd507U, 0x3070dd17U, 0xf70e5939U, 0xffc00b31U, 0x68581511U,
		0x64f98fa7U, 0xbefa4fa4U,
	};
	static const uint32_t sha384_initial[] = {
		0xcbbb9d5dU, 0xc1059ed8U, 0x629a292aU, 0x367cd507U, 0x9159015aU, 0x3070dd17U,
		0x152fecd8U, 0xf70e5939U, 0x67332667U, 0xffc00b31U, 0x8eb44a87U, 0x68581511U,
		0xdb0c2e0dU, 0x64f98fa7U, 0x47b5481dU, 0xbefa4fa4U,
	};
	/* SHA-224 and SHA-384 are SHA-256 and SHA-512 from another initial value, cut short */
	static const struct crypto_bao1x_hash_algo algos[] = {
		[CRYPTO_HASH_ALGO_SHA224] = {HASH_CRFUNC_SHA256, 64, 32, 28, 8, sha224_initial},
		[CRYPTO_HASH_ALGO_SHA256] = {HASH_CRFUNC_SHA256, 64, 32, 32, 8, NULL},
		[CRYPTO_HASH_ALGO_SHA384] = {HASH_CRFUNC_SHA512, 128, 64, 48, 16, sha384_initial},
		[CRYPTO_HASH_ALGO_SHA512] = {HASH_CRFUNC_SHA512, 128, 64, 64, 16, NULL},
	};
	struct crypto_bao1x_hash_data *data = dev->data;
	struct crypto_bao1x_hash_session *session = NULL;

	if ((size_t)algo >= ARRAY_SIZE(algos) || algos[algo].block_size == 0U) {
		LOG_ERR("unsupported algorithm %d", algo);
		return -ENOTSUP;
	}

	if ((ctx->flags & ~(CAP_SEPARATE_IO_BUFS | CAP_SYNC_OPS)) != 0U) {
		LOG_ERR("unsupported flags 0x%x", ctx->flags);
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ARRAY_FOR_EACH_PTR(data->sessions, candidate) {
		if (!candidate->in_use) {
			session = candidate;
			session->in_use = true;
			break;
		}
	}
	k_mutex_unlock(&data->lock);

	if (session == NULL) {
		LOG_ERR("no free session");
		return -ENOSPC;
	}

	session->algo = &algos[algo];
	crypto_bao1x_hash_reset(session);

	ctx->drv_sessn_state = session;
	ctx->hash_hndlr = crypto_bao1x_hash_handler;
	ctx->started = false;
	ctx->device = dev;

	return 0;
}

static int crypto_bao1x_hash_free_session(const struct device *dev, struct hash_ctx *ctx)
{
	struct crypto_bao1x_hash_data *data = dev->data;
	struct crypto_bao1x_hash_session *session = ctx->drv_sessn_state;

	if (session == NULL) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	memset(session, 0, sizeof(*session));
	k_mutex_unlock(&data->lock);

	ctx->drv_sessn_state = NULL;

	return 0;
}

static int crypto_bao1x_hash_init(const struct device *dev)
{
	/*
	 * The constants of SHA-256 and SHA-512 in the order in which the block keeps them:
	 * the initial value and the round constants of SHA-256, then those of SHA-512, of
	 * each 64 bit word the upper half first (FIPS 180-4, 4.2.2, 4.2.3, 5.3.3, 5.3.5).
	 */
	static const uint32_t constants[] = {
		0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU,
		0x1f83d9abU, 0x5be0cd19U,

		0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U,
		0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
		0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U,
		0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
		0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
		0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
		0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
		0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
		0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU,
		0x5b9cca4fU, 0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
		0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,

		0x6a09e667U, 0xf3bcc908U, 0xbb67ae85U, 0x84caa73bU, 0x3c6ef372U, 0xfe94f82bU,
		0xa54ff53aU, 0x5f1d36f1U, 0x510e527fU, 0xade682d1U, 0x9b05688cU, 0x2b3e6c1fU,
		0x1f83d9abU, 0xfb41bd6bU, 0x5be0cd19U, 0x137e2179U,

		0x428a2f98U, 0xd728ae22U, 0x71374491U, 0x23ef65cdU, 0xb5c0fbcfU, 0xec4d3b2fU,
		0xe9b5dba5U, 0x8189dbbcU, 0x3956c25bU, 0xf348b538U, 0x59f111f1U, 0xb605d019U,
		0x923f82a4U, 0xaf194f9bU, 0xab1c5ed5U, 0xda6d8118U, 0xd807aa98U, 0xa3030242U,
		0x12835b01U, 0x45706fbeU, 0x243185beU, 0x4ee4b28cU, 0x550c7dc3U, 0xd5ffb4e2U,
		0x72be5d74U, 0xf27b896fU, 0x80deb1feU, 0x3b1696b1U, 0x9bdc06a7U, 0x25c71235U,
		0xc19bf174U, 0xcf692694U, 0xe49b69c1U, 0x9ef14ad2U, 0xefbe4786U, 0x384f25e3U,
		0x0fc19dc6U, 0x8b8cd5b5U, 0x240ca1ccU, 0x77ac9c65U, 0x2de92c6fU, 0x592b0275U,
		0x4a7484aaU, 0x6ea6e483U, 0x5cb0a9dcU, 0xbd41fbd4U, 0x76f988daU, 0x831153b5U,
		0x983e5152U, 0xee66dfabU, 0xa831c66dU, 0x2db43210U, 0xb00327c8U, 0x98fb213fU,
		0xbf597fc7U, 0xbeef0ee4U, 0xc6e00bf3U, 0x3da88fc2U, 0xd5a79147U, 0x930aa725U,
		0x06ca6351U, 0xe003826fU, 0x14292967U, 0x0a0e6e70U, 0x27b70a85U, 0x46d22ffcU,
		0x2e1b2138U, 0x5c26c926U, 0x4d2c6dfcU, 0x5ac42aedU, 0x53380d13U, 0x9d95b3dfU,
		0x650a7354U, 0x8baf63deU, 0x766a0abbU, 0x3c77b2a8U, 0x81c2c92eU, 0x47edaee6U,
		0x92722c85U, 0x1482353bU, 0xa2bfe8a1U, 0x4cf10364U, 0xa81a664bU, 0xbc423001U,
		0xc24b8b70U, 0xd0f89791U, 0xc76c51a3U, 0x0654be30U, 0xd192e819U, 0xd6ef5218U,
		0xd6990624U, 0x5565a910U, 0xf40e3585U, 0x5771202aU, 0x106aa070U, 0x32bbd1b8U,
		0x19a4c116U, 0xb8d2d0c8U, 0x1e376c08U, 0x5141ab53U, 0x2748774cU, 0xdf8eeb99U,
		0x34b0bcb5U, 0xe19b48a8U, 0x391c0cb3U, 0xc5c95a63U, 0x4ed8aa4aU, 0xe3418acbU,
		0x5b9cca4fU, 0x7763e373U, 0x682e6ff3U, 0xd6b2b8a3U, 0x748f82eeU, 0x5defb2fcU,
		0x78a5636fU, 0x43172f60U, 0x84c87814U, 0xa1f0ab72U, 0x8cc70208U, 0x1a6439ecU,
		0x90befffaU, 0x23631e28U, 0xa4506cebU, 0xde82bde9U, 0xbef9a3f7U, 0xb2c67915U,
		0xc67178f2U, 0xe372532bU, 0xca273eceU, 0xea26619cU, 0xd186b8c7U, 0x21c0c207U,
		0xeada7dd6U, 0xcde0eb1eU, 0xf57d4f7fU, 0xee6ed178U, 0x06f067aaU, 0x72176fbaU,
		0x0a637dc5U, 0xa2c898a6U, 0x113f9804U, 0xbef90daeU, 0x1b710b35U, 0x131c471bU,
		0x28db77f5U, 0x23047d84U, 0x32caab7bU, 0x40c72493U, 0x3c9ebe0aU, 0x15c9bebcU,
		0x431d67c4U, 0x9c100d4cU, 0x4cc5d4beU, 0xcb3e42b6U, 0x597f299cU, 0xfc657e2aU,
		0x5fcb6fabU, 0x3ad6faecU, 0x6c44198cU, 0x4a475817U,
	};
	struct crypto_bao1x_hash_data *data = dev->data;
	mm_reg_t ctrl;
	mm_reg_t ram;

	DEVICE_MMIO_NAMED_MAP(dev, hash, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, ctrl, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, ram, K_MEM_CACHE_NONE);
	ctrl = DEVICE_MMIO_NAMED_GET(dev, ctrl);
	ram = DEVICE_MMIO_NAMED_GET(dev, ram);

	k_mutex_init(&data->lock);

	/* The clocks of the blocks run after a reset, unless something gated them */
	sys_write32(sys_read32(ctrl + SCE_SUBCLKEN) | SCE_SUBCLKEN_HASH, ctrl + SCE_SUBCLKEN);

	for (size_t i = 0; i < HASH_SEGPTR_COUNT; i++) {
		sys_write32(0, DEVICE_MMIO_NAMED_GET(dev, hash) + HASH_SEGPTR(i));
	}

	/*
	 * The block has a RAM of its own for the constants, which it keeps until the chip
	 * loses power. The words after those of SHA-2 belong to algorithms that this
	 * driver does not use.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(constants); i++) {
		sys_write32(constants[i], ram + HASH_SEG_INIT + i * sizeof(uint32_t));
	}

	return crypto_bao1x_hash_run(dev, HASH_CRFUNC_INIT, 0, 0);
}

static DEVICE_API(crypto, crypto_bao1x_hash_api) = {
	.query_hw_caps = crypto_bao1x_hash_query_caps,
	.hash_begin_session = crypto_bao1x_hash_begin_session,
	.hash_free_session = crypto_bao1x_hash_free_session,
};

#define CRYPTO_BAO1X_HASH_INIT(n)                                                                  \
	static struct crypto_bao1x_hash_data crypto_bao1x_hash_data_##n;                           \
                                                                                                   \
	static const struct crypto_bao1x_hash_config crypto_bao1x_hash_cfg_##n = {                 \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(hash, DT_DRV_INST(n)),                          \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ctrl, DT_DRV_INST(n)),                          \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ram, DT_DRV_INST(n)),                           \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, crypto_bao1x_hash_init, NULL, &crypto_bao1x_hash_data_##n,        \
			      &crypto_bao1x_hash_cfg_##n, POST_KERNEL,                             \
			      CONFIG_CRYPTO_INIT_PRIORITY, &crypto_bao1x_hash_api);

DT_INST_FOREACH_STATUS_OKAY(CRYPTO_BAO1X_HASH_INIT)
