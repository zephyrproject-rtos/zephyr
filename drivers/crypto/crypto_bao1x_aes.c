/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_aes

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

LOG_MODULE_REGISTER(crypto_bao1x_aes, CONFIG_CRYPTO_LOG_LEVEL);

/* Global registers of the engine */
#define SCE_SUBCLKEN      0x04
#define SCE_SUBCLKEN_SDMA BIT(0)
#define SCE_SUBCLKEN_AES  BIT(1)

/* Registers of the AES block */
#define AES_CRFUNC    0x00
#define AES_AR        0x04
#define AES_FR        0x0c
#define AES_OPT1      0x10
#define AES_OPT2      0x14
#define AES_OPTLTX    0x18
#define AES_SEGPTR(n) (0x30 + 4 * (n))

#define AES_CRFUNC_KS  0U
#define AES_CRFUNC_ENC 1U
#define AES_CRFUNC_DEC 2U

#define AES_AR_START 0x5aU

#define AES_FR_MFSM_DONE BIT(0)
#define AES_FR_ALL       GENMASK(3, 0)

#define AES_OPT1_KLEN     GENMASK(3, 0)
#define AES_OPT1_KLEN_128 0U
#define AES_OPT1_KLEN_192 1U
#define AES_OPT1_KLEN_256 2U
#define AES_OPT1_MODE     GENMASK(7, 4)
#define AES_OPT1_MODE_ECB 0U
#define AES_OPT1_MODE_CBC 1U
#define AES_OPT1_MODE_CTR 2U
#define AES_OPT1_MODE_OFB 3U
#define AES_OPT1_MODE_CFB 4U

/* The counter of the CTR mode is the last word of the block, not the first */
#define AES_OPTLTX_CTR_WORD3 BIT(5)

/* The pointers into the segments: the IV, which is in the key segment, the key, in, out */
#define AES_SEGPTR_COUNT 4

/* The segments of the block in the RAM of the engine, from the key segment on */
#define AES_SEG_AKEY 0x000
#define AES_SEG_AIB  0x100
#define AES_SEG_AOB  0x200
#define AES_SEG_SIZE 0x100

#define AES_BLOCK_SIZE 16U
#define AES_CTR_LEN    32U
#define AES_TIMEOUT_US 10000U

#define AES_CAPS (CAP_RAW_KEY | CAP_SEPARATE_IO_BUFS | CAP_SYNC_OPS | CAP_NO_IV_PREFIX)

struct crypto_bao1x_aes_session {
	bool in_use;
	enum cipher_mode mode;
	enum cipher_op op;
	uint8_t key_len;
	uint8_t key[32];
};

struct crypto_bao1x_aes_config {
	DEVICE_MMIO_NAMED_ROM(aes);
	DEVICE_MMIO_NAMED_ROM(ctrl);
	DEVICE_MMIO_NAMED_ROM(ram);
};

struct crypto_bao1x_aes_data {
	DEVICE_MMIO_NAMED_RAM(aes);
	DEVICE_MMIO_NAMED_RAM(ctrl);
	DEVICE_MMIO_NAMED_RAM(ram);
	struct k_mutex lock;
	/* The session whose key schedule the block holds, and the clears of the RAM by then */
	const struct crypto_bao1x_aes_session *loaded;
	uint32_t clears;
	struct crypto_bao1x_aes_session sessions[CONFIG_CRYPTO_BAO1X_AES_MAX_SESSION];
};

#define DEV_CFG(dev)  ((const struct crypto_bao1x_aes_config *)(dev)->config)
#define DEV_DATA(dev) ((struct crypto_bao1x_aes_data *)(dev)->data)

/*
 * The block takes the bytes of a key or a text as big endian words. Writes whole blocks,
 * and zeroes after the last byte.
 */
static void crypto_bao1x_aes_write(mm_reg_t to, const uint8_t *from, size_t len)
{
	for (size_t i = 0; i < ROUND_UP(len, AES_BLOCK_SIZE); i += sizeof(uint32_t)) {
		uint8_t word[sizeof(uint32_t)] = {0};

		if (i < len) {
			memcpy(word, &from[i], MIN(len - i, sizeof(word)));
		}
		sys_write32(sys_get_be32(word), to + i);
	}
}

static void crypto_bao1x_aes_read(mm_reg_t from, uint8_t *to, size_t len)
{
	for (size_t i = 0; i < len; i += sizeof(uint32_t)) {
		uint8_t word[sizeof(uint32_t)];

		sys_put_be32(sys_read32(from + i), word);
		memcpy(&to[i], word, MIN(len - i, sizeof(word)));
	}
}

static int crypto_bao1x_aes_run(const struct device *dev, uint32_t func)
{
	const mm_reg_t aes = DEVICE_MMIO_NAMED_GET(dev, aes);

	sys_write32(func, aes + AES_CRFUNC);
	sys_write32(AES_FR_ALL, aes + AES_FR);
	sys_write32(AES_AR_START, aes + AES_AR);

	if (!WAIT_FOR((sys_read32(aes + AES_FR) & AES_FR_MFSM_DONE) != 0U, AES_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_ERR("function %u did not finish", func);
		return -EIO;
	}

	sys_write32(AES_FR_ALL, aes + AES_FR);

	return 0;
}

/*
 * Runs the text through the block in the mode of the session. The block keeps the IV in
 * the first words of the key segment and writes the next one back there after every
 * block, so a text that is longer than the input segment goes through in pieces. Only
 * the last block may be short, in the modes that make a key stream.
 */
static int crypto_bao1x_aes_crypt(const struct device *dev,
				  const struct crypto_bao1x_aes_session *session, const uint8_t *in,
				  uint8_t *out, size_t len, const uint8_t *iv)
{
	static const uint8_t modes[] = {
		[CRYPTO_CIPHER_MODE_ECB] = AES_OPT1_MODE_ECB,
		[CRYPTO_CIPHER_MODE_CBC] = AES_OPT1_MODE_CBC,
		[CRYPTO_CIPHER_MODE_CTR] = AES_OPT1_MODE_CTR,
		[CRYPTO_CIPHER_MODE_CFB] = AES_OPT1_MODE_CFB,
		[CRYPTO_CIPHER_MODE_OFB] = AES_OPT1_MODE_OFB,
	};
	struct crypto_bao1x_aes_data *data = dev->data;
	const mm_reg_t aes = DEVICE_MMIO_NAMED_GET(dev, aes);
	const mm_reg_t ram = DEVICE_MMIO_NAMED_GET(dev, ram);
	const uint32_t klen = (session->key_len == 16U)   ? AES_OPT1_KLEN_128
			      : (session->key_len == 24U) ? AES_OPT1_KLEN_192
							  : AES_OPT1_KLEN_256;
	int ret = 0;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	bao1x_sce_lock();

	/* The public key engine clears the RAM of the SCE, and the key schedule with it */
	if (data->loaded != session || data->clears != bao1x_sce_clears()) {
		data->loaded = NULL;
		crypto_bao1x_aes_write(ram + AES_SEG_AKEY, session->key, session->key_len);
		sys_write32(FIELD_PREP(AES_OPT1_KLEN, klen), aes + AES_OPT1);
		sys_write32(0, aes + AES_OPTLTX);
		ret = crypto_bao1x_aes_run(dev, AES_CRFUNC_KS);
		if (ret != 0) {
			goto unlock;
		}
		data->loaded = session;
		data->clears = bao1x_sce_clears();
	}

	if (iv != NULL) {
		crypto_bao1x_aes_write(ram + AES_SEG_AKEY, iv, AES_BLOCK_SIZE);
	}

	sys_write32(FIELD_PREP(AES_OPT1_KLEN, klen) |
			    FIELD_PREP(AES_OPT1_MODE, modes[session->mode]),
		    aes + AES_OPT1);
	sys_write32((session->mode == CRYPTO_CIPHER_MODE_CTR) ? AES_OPTLTX_CTR_WORD3 : 0U,
		    aes + AES_OPTLTX);

	while (len > 0U) {
		const size_t chunk = MIN(len, AES_SEG_SIZE);

		crypto_bao1x_aes_write(ram + AES_SEG_AIB, in, chunk);
		sys_write32(DIV_ROUND_UP(chunk, AES_BLOCK_SIZE) - 1U, aes + AES_OPT2);
		ret = crypto_bao1x_aes_run(dev, (session->op == CRYPTO_CIPHER_OP_ENCRYPT)
							? AES_CRFUNC_ENC
							: AES_CRFUNC_DEC);
		if (ret != 0) {
			break;
		}
		crypto_bao1x_aes_read(ram + AES_SEG_AOB, out, chunk);

		in += chunk;
		out += chunk;
		len -= chunk;
	}

unlock:
	bao1x_sce_unlock();
	k_mutex_unlock(&data->lock);

	return ret;
}

static int crypto_bao1x_aes_ecb(struct cipher_ctx *ctx, struct cipher_pkt *pkt)
{
	int ret;

	if (pkt->in_len != AES_BLOCK_SIZE) {
		LOG_ERR("ECB takes one block");
		return -EINVAL;
	}

	if (pkt->out_buf_max < AES_BLOCK_SIZE) {
		return -ENOMEM;
	}

	ret = crypto_bao1x_aes_crypt(ctx->device, ctx->drv_sessn_state, pkt->in_buf, pkt->out_buf,
				     pkt->in_len, NULL);
	if (ret == 0) {
		pkt->out_len = pkt->in_len;
	}

	return ret;
}

static int crypto_bao1x_aes_cbc(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	const struct crypto_bao1x_aes_session *session = ctx->drv_sessn_state;
	const bool prefix = (ctx->flags & CAP_NO_IV_PREFIX) == 0U;
	const uint8_t *in = pkt->in_buf;
	uint8_t *out = pkt->out_buf;
	size_t len = pkt->in_len;
	size_t out_len = pkt->in_len;
	int ret;

	/* Unless the session says otherwise, the IV goes in front of the ciphertext */
	if (prefix && session->op == CRYPTO_CIPHER_OP_ENCRYPT) {
		out_len += AES_BLOCK_SIZE;
	} else if (prefix) {
		if (len < AES_BLOCK_SIZE) {
			return -EINVAL;
		}
		iv = (uint8_t *)in;
		in += AES_BLOCK_SIZE;
		len -= AES_BLOCK_SIZE;
		out_len = len;
	}

	if ((len % AES_BLOCK_SIZE) != 0U) {
		LOG_ERR("CBC takes whole blocks");
		return -EINVAL;
	}

	if ((size_t)pkt->out_buf_max < out_len) {
		return -ENOMEM;
	}

	if (prefix && session->op == CRYPTO_CIPHER_OP_ENCRYPT) {
		memcpy(out, iv, AES_BLOCK_SIZE);
		out += AES_BLOCK_SIZE;
	}

	ret = crypto_bao1x_aes_crypt(ctx->device, session, in, out, len, iv);
	if (ret == 0) {
		pkt->out_len = out_len;
	}

	return ret;
}

/* CTR, CFB and OFB: the ciphertext is as long as the plaintext, whatever its length */
static int crypto_bao1x_aes_stream(struct cipher_ctx *ctx, struct cipher_pkt *pkt,
				   const uint8_t *iv)
{
	int ret;

	if (pkt->out_buf_max < pkt->in_len) {
		return -ENOMEM;
	}

	ret = crypto_bao1x_aes_crypt(ctx->device, ctx->drv_sessn_state, pkt->in_buf, pkt->out_buf,
				     pkt->in_len, iv);
	if (ret == 0) {
		pkt->out_len = pkt->in_len;
	}

	return ret;
}

static int crypto_bao1x_aes_ctr(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	uint8_t counter[AES_BLOCK_SIZE] = {0};

	/* The block counts in the last 32 bits, from zero */
	memcpy(counter, iv, AES_BLOCK_SIZE - AES_CTR_LEN / BITS_PER_BYTE);

	return crypto_bao1x_aes_stream(ctx, pkt, counter);
}

static int crypto_bao1x_aes_cfb_ofb(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	return crypto_bao1x_aes_stream(ctx, pkt, iv);
}

static int crypto_bao1x_aes_query_caps(const struct device *dev)
{
	ARG_UNUSED(dev);

	return AES_CAPS;
}

static int crypto_bao1x_aes_begin_session(const struct device *dev, struct cipher_ctx *ctx,
					  enum cipher_algo algo, enum cipher_mode mode,
					  enum cipher_op op_type)
{
	struct crypto_bao1x_aes_data *data = dev->data;
	struct crypto_bao1x_aes_session *session = NULL;

	if (algo != CRYPTO_CIPHER_ALGO_AES) {
		LOG_ERR("unsupported algorithm %d", algo);
		return -ENOTSUP;
	}

	if ((ctx->flags & ~AES_CAPS) != 0U) {
		LOG_ERR("unsupported flags 0x%x", ctx->flags);
		return -ENOTSUP;
	}

	if (ctx->keylen != 16U && ctx->keylen != 24U && ctx->keylen != 32U) {
		LOG_ERR("unsupported key length %u", ctx->keylen);
		return -EINVAL;
	}

	switch (mode) {
	case CRYPTO_CIPHER_MODE_ECB:
		ctx->ops.block_crypt_hndlr = crypto_bao1x_aes_ecb;
		break;
	case CRYPTO_CIPHER_MODE_CBC:
		ctx->ops.cbc_crypt_hndlr = crypto_bao1x_aes_cbc;
		break;
	case CRYPTO_CIPHER_MODE_CTR:
		if (ctx->mode_params.ctr_info.ctr_len != AES_CTR_LEN) {
			LOG_ERR("the counter has %u bits", AES_CTR_LEN);
			return -EINVAL;
		}
		ctx->ops.ctr_crypt_hndlr = crypto_bao1x_aes_ctr;
		break;
	case CRYPTO_CIPHER_MODE_CFB:
		ctx->ops.cfb_crypt_hndlr = crypto_bao1x_aes_cfb_ofb;
		break;
	case CRYPTO_CIPHER_MODE_OFB:
		ctx->ops.ofb_crypt_hndlr = crypto_bao1x_aes_cfb_ofb;
		break;
	default:
		LOG_ERR("unsupported mode %d", mode);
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

	session->mode = mode;
	session->op = op_type;
	session->key_len = ctx->keylen;
	memcpy(session->key, ctx->key.bit_stream, ctx->keylen);

	ctx->ops.cipher_mode = mode;
	ctx->drv_sessn_state = session;
	ctx->device = dev;

	return 0;
}

static int crypto_bao1x_aes_free_session(const struct device *dev, struct cipher_ctx *ctx)
{
	struct crypto_bao1x_aes_data *data = dev->data;
	struct crypto_bao1x_aes_session *session = ctx->drv_sessn_state;

	if (session == NULL) {
		return -EINVAL;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	if (data->loaded == session) {
		data->loaded = NULL;
	}
	memset(session, 0, sizeof(*session));
	k_mutex_unlock(&data->lock);

	ctx->drv_sessn_state = NULL;

	return 0;
}

static int crypto_bao1x_aes_init(const struct device *dev)
{
	struct crypto_bao1x_aes_data *data = dev->data;
	mm_reg_t ctrl;

	DEVICE_MMIO_NAMED_MAP(dev, aes, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, ctrl, K_MEM_CACHE_NONE);
	DEVICE_MMIO_NAMED_MAP(dev, ram, K_MEM_CACHE_NONE);
	ctrl = DEVICE_MMIO_NAMED_GET(dev, ctrl);

	k_mutex_init(&data->lock);

	/* The clocks of the blocks run after a reset, unless something gated them */
	sys_write32(sys_read32(ctrl + SCE_SUBCLKEN) | SCE_SUBCLKEN_AES | SCE_SUBCLKEN_SDMA,
		    ctrl + SCE_SUBCLKEN);

	for (size_t i = 0; i < AES_SEGPTR_COUNT; i++) {
		sys_write32(0, DEVICE_MMIO_NAMED_GET(dev, aes) + AES_SEGPTR(i));
	}

	return 0;
}

static DEVICE_API(crypto, crypto_bao1x_aes_api) = {
	.query_hw_caps = crypto_bao1x_aes_query_caps,
	.cipher_begin_session = crypto_bao1x_aes_begin_session,
	.cipher_free_session = crypto_bao1x_aes_free_session,
};

#define CRYPTO_BAO1X_AES_INIT(n)                                                                   \
	static struct crypto_bao1x_aes_data crypto_bao1x_aes_data_##n;                             \
                                                                                                   \
	static const struct crypto_bao1x_aes_config crypto_bao1x_aes_cfg_##n = {                   \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(aes, DT_DRV_INST(n)),                           \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ctrl, DT_DRV_INST(n)),                          \
		DEVICE_MMIO_NAMED_ROM_INIT_BY_NAME(ram, DT_DRV_INST(n)),                           \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, crypto_bao1x_aes_init, NULL, &crypto_bao1x_aes_data_##n,          \
			      &crypto_bao1x_aes_cfg_##n, POST_KERNEL, CONFIG_CRYPTO_INIT_PRIORITY, \
			      &crypto_bao1x_aes_api);

DT_INST_FOREACH_STATUS_OKAY(CRYPTO_BAO1X_AES_INIT)
