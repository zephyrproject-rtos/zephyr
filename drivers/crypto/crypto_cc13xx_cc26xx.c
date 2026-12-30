/*
 * Copyright (c) 2026 BeagleBoard.org Foundation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_cc13xx_cc26xx_crypto

#include <string.h>

#include <zephyr/crypto/crypto.h>
#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <driverlib/aes.h>
#include <driverlib/prcm.h>
#include <inc/hw_crypto.h>
#include <inc/hw_memmap.h>
#include <inc/hw_types.h>

#include <ti/drivers/Power.h>
#include <ti/drivers/power/PowerCC26X2.h>

LOG_MODULE_REGISTER(crypto_cc13xx_cc26xx, CONFIG_CRYPTO_LOG_LEVEL);

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "Only one crypto instance is supported");

#define CRYPTO_CC13XX_CAPS (CAP_RAW_KEY | CAP_SEPARATE_IO_BUFS | CAP_SYNC_OPS | CAP_NO_IV_PREFIX)

/*
 * Key store area used for the plaintext key. A 256-bit key occupies two
 * consecutive areas, so use 6 (and 7) as TI's own SimpleLink drivers do.
 */
#define CRYPTO_CC13XX_KEY_AREA AES_KEY_AREA_6

/* The DMA length registers are 16 bits wide */
#define CRYPTO_CC13XX_MAX_DMA_LEN UINT16_MAX

/* GCM uses a 96-bit nonce followed by a 32-bit block counter */
#define CRYPTO_CC13XX_GCM_NONCE_LEN 12U

#define CRYPTO_CC13XX_IRQ_ALL                                                                      \
	(AES_DMA_IN_DONE | AES_RESULT_RDY | AES_DMA_BUS_ERR | AES_KEY_ST_WR_ERR | AES_KEY_ST_RD_ERR)

struct crypto_cc13xx_data {
	/* Serializes access to the single crypto engine */
	struct k_mutex lock;
	/* Given by the ISR when the engine reports RESULT_AVAIL */
	struct k_sem done;
};

static void crypto_cc13xx_isr(const struct device *dev)
{
	struct crypto_cc13xx_data *data = dev->data;

	/*
	 * AESWriteToKeyStore() toggles the NVIC line on its own, so ignore
	 * spurious entries where the result is not ready yet.
	 */
	if ((AESIntStatusRaw() & AES_RESULT_RDY) == 0U) {
		return;
	}

	AESIntClear(AES_RESULT_RDY);
	k_sem_give(&data->done);
}

static void crypto_cc13xx_power_on(void)
{
#ifdef CONFIG_PM
	Power_setDependency(PowerCC26XX_PERIPH_CRYPTO);
#else
	PRCMPowerDomainOn(PRCM_DOMAIN_PERIPH);
	PRCMPeripheralRunEnable(PRCM_PERIPH_CRYPTO);
	/* The CPU may sleep while waiting for the engine, so keep it clocked */
	PRCMPeripheralSleepEnable(PRCM_PERIPH_CRYPTO);
	PRCMPeripheralDeepSleepEnable(PRCM_PERIPH_CRYPTO);
	PRCMLoadSet();
	while (!PRCMLoadGet()) {
		continue;
	}

	while (PRCMPowerDomainsAllOn(PRCM_DOMAIN_PERIPH) != PRCM_DOMAIN_POWER_ON) {
		continue;
	}
#endif
}

static void crypto_cc13xx_acquire(const struct device *dev)
{
	struct crypto_cc13xx_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);

#ifdef CONFIG_PM
	/* Standby powers down the PERIPH domain, keep it on during the operation */
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
	crypto_cc13xx_power_on();
#endif
}

static void crypto_cc13xx_release(const struct device *dev)
{
	struct crypto_cc13xx_data *data = dev->data;

	irq_disable(DT_INST_IRQN(0));

	/* Plaintext keys must not linger in the key store */
	AESInvalidateKey(CRYPTO_CC13XX_KEY_AREA);
	AESInvalidateKey(CRYPTO_CC13XX_KEY_AREA + 1);

	/* Power down all sub-modules of the crypto engine */
	AESSelectAlgorithm(0);

#ifdef CONFIG_PM
	Power_releaseDependency(PowerCC26XX_PERIPH_CRYPTO);
	pm_policy_state_lock_put(PM_STATE_STANDBY, PM_ALL_SUBSTATES);
#endif

	k_mutex_unlock(&data->lock);
}

/* Bring the engine back to a clean state after a failed operation */
static void crypto_cc13xx_reset(void)
{
	uint32_t discard[AES_BLOCK_SIZE / sizeof(uint32_t)];

	AESDMAReset();
	AESReset();

	/*
	 * The resets do not flush the AES output buffer. A block left there by a
	 * failed DMA write would shift the output of all following operations.
	 * Reading it with the CPU does not release it, so let the DMA fetch it.
	 */
	AESSelectAlgorithm(AES_ALGSEL_AES);
	if ((AESGetCtrl() & CRYPTO_AESCTL_OUTPUT_READY) != 0U) {
		AESStartDMAOperation(NULL, 0, (uint8_t *)discard, sizeof(discard));
		(void)WAIT_FOR((AESGetCtrl() & CRYPTO_AESCTL_OUTPUT_READY) == 0U, 100, NULL);
		AESDMAReset();
	}

	/* A faulted DMA keeps asserting DMA_BUS_ERR until reset, so clear it last */
	AESIntClear(CRYPTO_CC13XX_IRQ_ALL);
}

/*
 * Load the key into the key store and from there into the AES engine.
 *
 * This is done before every operation, since the key store contents are lost
 * whenever the PERIPH power domain is turned off (e.g. in standby). The crypto
 * DMA can read both RAM and flash, so the key is used in place.
 */
static int crypto_cc13xx_load_key(struct cipher_ctx *ctx)
{
	if (AESWriteToKeyStore(ctx->key.bit_stream, ctx->keylen, CRYPTO_CC13XX_KEY_AREA) !=
	    AES_SUCCESS) {
		LOG_ERR("Failed to write key store");
		crypto_cc13xx_reset();
		return -EIO;
	}

	/*
	 * AESWriteToKeyStore() re-enables the CRYPTO IRQ in the NVIC. Keep it
	 * masked until the payload DMA is started.
	 */
	irq_disable(DT_INST_IRQN(0));

	AESSelectAlgorithm(AES_ALGSEL_AES);

	if (AESReadFromKeyStore(CRYPTO_CC13XX_KEY_AREA) != AES_SUCCESS) {
		LOG_ERR("Failed to load key from key store");
		return -EIO;
	}

	return 0;
}

static void crypto_cc13xx_set_iv(const uint8_t *iv)
{
	uint32_t iv_words[AES_BLOCK_SIZE / sizeof(uint32_t)];

	/* iv may be unaligned */
	memcpy(iv_words, iv, sizeof(iv_words));
	AESSetInitializationVector(iv_words);
}

/*
 * Run the payload DMA (in -> out) and wait for the AES engine to report that
 * the result is available. in_len may be zero for CCM with AAD only.
 */
static int crypto_cc13xx_run(const struct device *dev, const uint8_t *in, uint8_t *out,
			     uint32_t len)
{
	struct crypto_cc13xx_data *data = dev->data;
	int ret;

	/* Only RESULT_AVAIL is used to signal completion */
	AESIntDisable(AES_DMA_IN_DONE);
	AESIntClear(AES_DMA_IN_DONE);
	AESIntEnable(AES_RESULT_RDY);

	k_sem_reset(&data->done);
	irq_enable(DT_INST_IRQN(0));

	/* Clears pending RESULT_AVAIL / DMA_IN_DONE if len != 0 */
	AESStartDMAOperation(in, len, out, len);

	ret = k_sem_take(&data->done, K_MSEC(CONFIG_CRYPTO_CC13XX_CC26XX_TIMEOUT_MS));

	irq_disable(DT_INST_IRQN(0));

	/* DMA_BUS_ERR has no interrupt of its own, but stays set until cleared */
	if ((AESIntStatusRaw() & AES_DMA_BUS_ERR) != 0U) {
		LOG_ERR("AES DMA bus error");
		crypto_cc13xx_reset();
		return -EIO;
	}

	if (ret != 0) {
		LOG_ERR("AES operation timed out (irqstat 0x%08x)", AESIntStatusRaw());
		crypto_cc13xx_reset();
		return -ETIMEDOUT;
	}

	return 0;
}

/* ECB / CBC / CTR share the same flow and only differ in AESCTL and IV */
static int crypto_cc13xx_cipher(struct cipher_ctx *ctx, const uint8_t *in, uint8_t *out,
				uint32_t len, uint32_t ctrl, const uint8_t *iv)
{
	const struct device *dev = ctx->device;
	int ret;

	if (len > CRYPTO_CC13XX_MAX_DMA_LEN) {
		LOG_ERR("Input too long");
		return -EINVAL;
	}

	crypto_cc13xx_acquire(dev);

	ret = crypto_cc13xx_load_key(ctx);
	if (ret != 0) {
		goto out;
	}

	if (iv != NULL) {
		crypto_cc13xx_set_iv(iv);
	}

	AESSetCtrl(ctrl);
	AESSetDataLength(len);
	AESSetAuthLength(0);

	ret = crypto_cc13xx_run(dev, in, out, len);

out:
	crypto_cc13xx_release(dev);

	return ret;
}

static int crypto_cc13xx_ecb(struct cipher_ctx *ctx, struct cipher_pkt *pkt, bool encrypt)
{
	int ret;

	if (pkt->in_len <= 0 || (pkt->in_len % AES_BLOCK_SIZE) != 0) {
		LOG_ERR("ECB input length must be a non-zero multiple of %d", AES_BLOCK_SIZE);
		return -EINVAL;
	}

	if (pkt->out_buf_max < pkt->in_len) {
		LOG_ERR("Output buffer too small");
		return -EINVAL;
	}

	ret = crypto_cc13xx_cipher(ctx, pkt->in_buf, pkt->out_buf, pkt->in_len,
				   encrypt ? CRYPTO_AESCTL_DIR : 0, NULL);

	if (ret == 0) {
		pkt->out_len = pkt->in_len;
	}

	return ret;
}

static int crypto_cc13xx_ecb_encrypt(struct cipher_ctx *ctx, struct cipher_pkt *pkt)
{
	return crypto_cc13xx_ecb(ctx, pkt, true);
}

static int crypto_cc13xx_ecb_decrypt(struct cipher_ctx *ctx, struct cipher_pkt *pkt)
{
	return crypto_cc13xx_ecb(ctx, pkt, false);
}

static int crypto_cc13xx_cbc_encrypt(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	int out_offset = 0;
	int ret;

	if (pkt->in_len <= 0 || (pkt->in_len % AES_BLOCK_SIZE) != 0) {
		LOG_ERR("CBC input length must be a non-zero multiple of %d", AES_BLOCK_SIZE);
		return -EINVAL;
	}

	if ((ctx->flags & CAP_NO_IV_PREFIX) == 0U) {
		/* Prefix the IV to the ciphertext */
		out_offset = AES_BLOCK_SIZE;
	}

	if (pkt->out_buf_max < pkt->in_len + out_offset) {
		LOG_ERR("Output buffer too small");
		return -EINVAL;
	}

	ret = crypto_cc13xx_cipher(ctx, pkt->in_buf, pkt->out_buf + out_offset, pkt->in_len,
				   CRYPTO_AESCTL_CBC | CRYPTO_AESCTL_DIR, iv);
	if (ret != 0) {
		return ret;
	}

	if (out_offset != 0) {
		memcpy(pkt->out_buf, iv, AES_BLOCK_SIZE);
	}

	pkt->out_len = pkt->in_len + out_offset;

	return 0;
}

static int crypto_cc13xx_cbc_decrypt(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	int in_offset = 0;
	int len;
	int ret;

	if ((ctx->flags & CAP_NO_IV_PREFIX) == 0U) {
		/* The IV is prefixed to the ciphertext */
		in_offset = AES_BLOCK_SIZE;
	}

	len = pkt->in_len - in_offset;

	if (len <= 0 || (len % AES_BLOCK_SIZE) != 0) {
		LOG_ERR("CBC input length must be a non-zero multiple of %d", AES_BLOCK_SIZE);
		return -EINVAL;
	}

	if (pkt->out_buf_max < len) {
		LOG_ERR("Output buffer too small");
		return -EINVAL;
	}

	ret = crypto_cc13xx_cipher(ctx, pkt->in_buf + in_offset, pkt->out_buf, len,
				   CRYPTO_AESCTL_CBC, iv);
	if (ret == 0) {
		pkt->out_len = len;
	}

	return ret;
}

static int crypto_cc13xx_ctr(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	uint8_t ctr_block[AES_BLOCK_SIZE] = {0};
	uint32_t ctr_len = ctx->mode_params.ctr_info.ctr_len;
	uint32_t ctrl = CRYPTO_AESCTL_CTR | CRYPTO_AESCTL_DIR;
	int ret;

	switch (ctr_len) {
	case 32:
		ctrl |= CRYPTO_AESCTL_CTR_WIDTH_32_BIT;
		break;
	case 64:
		ctrl |= CRYPTO_AESCTL_CTR_WIDTH_64_BIT;
		break;
	case 96:
		ctrl |= CRYPTO_AESCTL_CTR_WIDTH_96_BIT;
		break;
	case 128:
		ctrl |= CRYPTO_AESCTL_CTR_WIDTH_128_BIT;
		break;
	default:
		LOG_ERR("Unsupported counter length %u", ctr_len);
		return -EINVAL;
	}

	if (pkt->in_len <= 0) {
		LOG_ERR("Invalid input length");
		return -EINVAL;
	}

	if (pkt->out_buf_max < pkt->in_len) {
		LOG_ERR("Output buffer too small");
		return -EINVAL;
	}

	/* Counter block is IV || counter, with the counter starting at zero */
	memcpy(ctr_block, iv, AES_BLOCK_SIZE - (ctr_len / 8U));

	ret = crypto_cc13xx_cipher(ctx, pkt->in_buf, pkt->out_buf, pkt->in_len, ctrl, ctr_block);
	if (ret == 0) {
		pkt->out_len = pkt->in_len;
	}

	return ret;
}

static void crypto_cc13xx_ccm_setup(struct cipher_ctx *ctx, const uint8_t *nonce, bool encrypt)
{
	uint16_t nonce_len = ctx->mode_params.ccm_info.nonce_len;

	AESWriteCCMInitializationVector(nonce, nonce_len);
	AESConfigureCCMCtrl(nonce_len, ctx->mode_params.ccm_info.tag_len, encrypt);
}

static void crypto_cc13xx_gcm_setup(const uint8_t *nonce, bool encrypt)
{
	uint8_t iv[AES_BLOCK_SIZE];

	/* Initial counter block is nonce || 1 */
	memcpy(iv, nonce, CRYPTO_CC13XX_GCM_NONCE_LEN);
	sys_put_be32(1U, &iv[CRYPTO_CC13XX_GCM_NONCE_LEN]);
	crypto_cc13xx_set_iv(iv);

	/* The engine derives the GHASH key and the encrypted Y0 on its own */
	AESSetCtrl(CRYPTO_AESCTL_GCM_M | CRYPTO_AESCTL_CTR | CRYPTO_AESCTL_CTR_WIDTH_32_BIT |
		   CRYPTO_AESCTL_SAVE_CONTEXT | (encrypt ? CRYPTO_AESCTL_DIR : 0));
}

/* CCM and GCM share the same flow and only differ in the IV and AESCTL */
static int crypto_cc13xx_aead(struct cipher_ctx *ctx, struct cipher_aead_pkt *aead_op,
			      uint8_t *nonce, bool encrypt)
{
	bool gcm = (ctx->ops.cipher_mode == CRYPTO_CIPHER_MODE_GCM);
	const struct device *dev = ctx->device;
	struct cipher_pkt *pkt = aead_op->pkt;
	uint16_t tag_len =
		gcm ? ctx->mode_params.gcm_info.tag_len : ctx->mode_params.ccm_info.tag_len;
	uint8_t tag[AES_TAG_LENGTH_BYTES];
	uint8_t diff = 0;
	int ret;

	if (pkt->in_len < 0 || pkt->in_len > CRYPTO_CC13XX_MAX_DMA_LEN ||
	    aead_op->ad_len > CRYPTO_CC13XX_MAX_DMA_LEN ||
	    (pkt->in_len == 0 && aead_op->ad_len == 0)) {
		LOG_ERR("Invalid input length");
		return -EINVAL;
	}

	if (pkt->out_buf_max < pkt->in_len) {
		LOG_ERR("Output buffer too small");
		return -EINVAL;
	}

	crypto_cc13xx_acquire(dev);

	ret = crypto_cc13xx_load_key(ctx);
	if (ret != 0) {
		goto out;
	}

	if (gcm) {
		crypto_cc13xx_gcm_setup(nonce, encrypt);
	} else {
		crypto_cc13xx_ccm_setup(ctx, nonce, encrypt);
	}

	AESSetDataLength(pkt->in_len);
	AESSetAuthLength(aead_op->ad_len);

	if (aead_op->ad_len != 0U) {
		/* AAD is short, poll for DMA_IN_DONE with the NVIC line masked */
		AESStartDMAOperation(aead_op->ad, aead_op->ad_len, NULL, 0);
		if (AESWaitForIRQFlags(AES_DMA_IN_DONE | AES_DMA_BUS_ERR) & AES_DMA_BUS_ERR) {
			LOG_ERR("AES DMA bus error (AAD)");
			crypto_cc13xx_reset();
			ret = -EIO;
			goto out;
		}
	}

	ret = crypto_cc13xx_run(dev, pkt->in_buf, pkt->out_buf, pkt->in_len);
	if (ret != 0) {
		goto out;
	}

	/* Waits for SAVED_CONTEXT_RDY, enabled by SAVE_CONTEXT in AESCTL */
	AESReadTag(tag, tag_len);

	if (encrypt) {
		memcpy(aead_op->tag, tag, tag_len);
	} else {
		/* Constant time tag comparison */
		for (uint16_t i = 0; i < tag_len; i++) {
			diff |= tag[i] ^ aead_op->tag[i];
		}

		if (diff != 0U) {
			LOG_ERR("Invalid tag");
			memset(pkt->out_buf, 0, pkt->in_len);
			ret = -EINVAL;
			goto out;
		}
	}

	pkt->out_len = pkt->in_len;

out:
	crypto_cc13xx_release(dev);

	return ret;
}

static int crypto_cc13xx_aead_encrypt(struct cipher_ctx *ctx, struct cipher_aead_pkt *aead_op,
				      uint8_t *nonce)
{
	return crypto_cc13xx_aead(ctx, aead_op, nonce, true);
}

static int crypto_cc13xx_aead_decrypt(struct cipher_ctx *ctx, struct cipher_aead_pkt *aead_op,
				      uint8_t *nonce)
{
	return crypto_cc13xx_aead(ctx, aead_op, nonce, false);
}

static int crypto_cc13xx_session_setup(const struct device *dev, struct cipher_ctx *ctx,
				       enum cipher_algo algo, enum cipher_mode mode,
				       enum cipher_op op_type)
{
	bool encrypt = (op_type == CRYPTO_CIPHER_OP_ENCRYPT);

	if (ctx->flags & ~CRYPTO_CC13XX_CAPS) {
		LOG_ERR("Unsupported flag");
		return -ENOTSUP;
	}

	if (algo != CRYPTO_CIPHER_ALGO_AES) {
		LOG_ERR("Unsupported algo");
		return -ENOTSUP;
	}

	if (ctx->keylen != AES_128_KEY_LENGTH_BYTES && ctx->keylen != AES_192_KEY_LENGTH_BYTES &&
	    ctx->keylen != AES_256_KEY_LENGTH_BYTES) {
		LOG_ERR("%u key size is not supported", ctx->keylen);
		return -EINVAL;
	}

	if (ctx->key.bit_stream == NULL) {
		LOG_ERR("No key provided");
		return -EINVAL;
	}

	switch (mode) {
	case CRYPTO_CIPHER_MODE_ECB:
		ctx->ops.block_crypt_hndlr =
			encrypt ? crypto_cc13xx_ecb_encrypt : crypto_cc13xx_ecb_decrypt;
		break;
	case CRYPTO_CIPHER_MODE_CBC:
		ctx->ops.cbc_crypt_hndlr =
			encrypt ? crypto_cc13xx_cbc_encrypt : crypto_cc13xx_cbc_decrypt;
		break;
	case CRYPTO_CIPHER_MODE_CTR:
		/* CTR decryption is the same operation as encryption */
		ctx->ops.ctr_crypt_hndlr = crypto_cc13xx_ctr;
		break;
	case CRYPTO_CIPHER_MODE_CCM: {
		uint16_t nonce_len = ctx->mode_params.ccm_info.nonce_len;
		uint16_t tag_len = ctx->mode_params.ccm_info.tag_len;

		if (nonce_len < 7U || nonce_len > 13U) {
			LOG_ERR("Unsupported CCM nonce length %u", nonce_len);
			return -EINVAL;
		}

		if (tag_len < 4U || tag_len > 16U || (tag_len % 2U) != 0U) {
			LOG_ERR("Unsupported CCM tag length %u", tag_len);
			return -EINVAL;
		}

		ctx->ops.ccm_crypt_hndlr =
			encrypt ? crypto_cc13xx_aead_encrypt : crypto_cc13xx_aead_decrypt;
		break;
	}
	case CRYPTO_CIPHER_MODE_GCM: {
		uint16_t nonce_len = ctx->mode_params.gcm_info.nonce_len;
		uint16_t tag_len = ctx->mode_params.gcm_info.tag_len;

		if (nonce_len != CRYPTO_CC13XX_GCM_NONCE_LEN) {
			LOG_ERR("Unsupported GCM nonce length %u", nonce_len);
			return -EINVAL;
		}

		/* Tag lengths allowed by NIST SP 800-38D */
		if (tag_len != 4U && tag_len != 8U && (tag_len < 12U || tag_len > 16U)) {
			LOG_ERR("Unsupported GCM tag length %u", tag_len);
			return -EINVAL;
		}

		ctx->ops.gcm_crypt_hndlr =
			encrypt ? crypto_cc13xx_aead_encrypt : crypto_cc13xx_aead_decrypt;
		break;
	}
	default:
		LOG_ERR("Unsupported mode");
		return -ENOTSUP;
	}

	ctx->ops.cipher_mode = mode;
	ctx->device = dev;

	return 0;
}

static int crypto_cc13xx_session_free(const struct device *dev, struct cipher_ctx *ctx)
{
	ARG_UNUSED(dev);

	ctx->ops.block_crypt_hndlr = NULL;
	ctx->device = NULL;

	return 0;
}

static int crypto_cc13xx_query_caps(const struct device *dev)
{
	ARG_UNUSED(dev);

	return CRYPTO_CC13XX_CAPS;
}

static int crypto_cc13xx_init(const struct device *dev)
{
	struct crypto_cc13xx_data *data = dev->data;

	k_mutex_init(&data->lock);
	k_sem_init(&data->done, 0, 1);

	crypto_cc13xx_power_on();

	AESDMAReset();
	AESReset();
	AESIntDisable(AES_DMA_IN_DONE | AES_RESULT_RDY);
	AESIntClear(CRYPTO_CC13XX_IRQ_ALL);
	AESSelectAlgorithm(0);

#ifdef CONFIG_PM
	/* Only keep the peripheral powered while an operation is running */
	Power_releaseDependency(PowerCC26XX_PERIPH_CRYPTO);
#endif

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), crypto_cc13xx_isr,
		    DEVICE_DT_INST_GET(0), 0);
	/* The IRQ is only enabled while waiting for a result */

	return 0;
}

static DEVICE_API(crypto, crypto_cc13xx_api) = {
	.cipher_begin_session = crypto_cc13xx_session_setup,
	.cipher_free_session = crypto_cc13xx_session_free,
	.query_hw_caps = crypto_cc13xx_query_caps,
};

static struct crypto_cc13xx_data crypto_cc13xx_dev_data;

DEVICE_DT_INST_DEFINE(0, crypto_cc13xx_init, NULL, &crypto_cc13xx_dev_data, NULL, POST_KERNEL,
		      CONFIG_CRYPTO_INIT_PRIORITY, &crypto_cc13xx_api);
