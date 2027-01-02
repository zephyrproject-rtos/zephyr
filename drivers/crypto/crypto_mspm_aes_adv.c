/*
 * Copyright (c) 2026 Texas Instruments Inc.
 * Copyright (c) 2026 Linumiz
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_mspm_aes_adv

#include <zephyr/crypto/cipher.h>
#include <zephyr/crypto/crypto.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(mspm_aes_adv, CONFIG_CRYPTO_LOG_LEVEL);

/* AES ADV registers */
#define MSPM_AES_ADV_PWREN			0x0800
#define MSPM_AES_ADV_RSTCTL			0x0804
#define MSPM_AES_ADV_STAT			0x0814
#define MSPM_AES_ADV_PDBGCTL			0x1018
#define MSPM_AES_ADV_CPUINT_IIDX		0x1020
#define MSPM_AES_ADV_CPUINT_IMASK		0x1028
#define MSPM_AES_ADV_CPUINT_RIS			0x1030
#define MSPM_AES_ADV_CPUINT_MIS			0x1038
#define MSPM_AES_ADV_CPUINT_ISET		0x1040
#define MSPM_AES_ADV_CPUINT_ICLR		0x1048
#define MSPM_AES_ADV_EVT_MODE			0x10E0
#define MSPM_AES_ADV_GCMCCM_TAG(n)		(0x1100 + 4 * (n))
#define MSPM_AES_ADV_GHASH_H(n)			(0x1110 + 4 * (n))
#define MSPM_AES_ADV_KEY(n)			(0x1120 + 4 * (n))
#define MSPM_AES_ADV_IV(n)			(0x1140 + 4 * (n))
#define MSPM_AES_ADV_CTRL			0x1150
#define MSPM_AES_ADV_C_LENGTH(n)		(0x1154 + 4 * (n))
#define MSPM_AES_ADV_AAD_LENGTH			0x115C
#define MSPM_AES_ADV_DATA(n)			(0x1160 + 4 * (n))
#define MSPM_AES_ADV_TAG(n)			(0x1170 + 4 * (n))
#define MSPM_AES_ADV_STATUS			0x1180
#define MSPM_AES_ADV_DATA_IN			0x1184
#define MSPM_AES_ADV_DATA_OUT			0x1188
#define MSPM_AES_ADV_FORCE_IN_AV		0x11D0
#define MSPM_AES_ADV_CCM_ALN_WRD		0x11D4
#define MSPM_AES_ADV_BLK_CNT(n)			(0x11D8 + 4 * (n))
#define MSPM_AES_ADV_DMA_HS			0x11F4

#define MSPM_AES_ADV_PWREN_MASK			BIT(0)
#define MSPM_AES_ADV_PWREN_KEY_MASK		GENMASK(31, 24)
#define MSPM_AES_ADV_PWREN_KEY			FIELD_PREP(MSPM_AES_ADV_PWREN_KEY_MASK, 0x26)

#define MSPM_AES_ADV_IMASK_OUTPUTRDY_MASK	BIT(0)
#define MSPM_AES_ADV_IMASK_INPUTRDY_MASK	BIT(1)
#define MSPM_AES_ADV_IMASK_INT_MASK		GENMASK(3, 0)
#define MSPM_AES_ADV_ICLR_INT_MASK		GENMASK(3, 0)
#define MSPM_AES_ADV_IIDX_OUTPUTRDY		0x1
#define MSPM_AES_ADV_IIDX_INPUTRDY		0x2
#define MSPM_AES_ADV_IIDX_CTXRDY		0x3

/* CTRL register fields */
#define MSPM_AES_ADV_CTRL_DIR			BIT(2)
#define MSPM_AES_ADV_CTRL_KEYSIZE		GENMASK(4, 3)
#define MSPM_AES_ADV_CTRL_CBC			BIT(5)
#define MSPM_AES_ADV_CTRL_CTR			BIT(6)
#define MSPM_AES_ADV_CTRL_CTR_WIDTH		GENMASK(8, 7)
#define MSPM_AES_ADV_CTRL_CFB			BIT(10)
#define MSPM_AES_ADV_CTRL_GCM			GENMASK(17, 16)
#define MSPM_AES_ADV_CTRL_CCM			BIT(18)
#define MSPM_AES_ADV_CTRL_CCML			GENMASK(21, 19)
#define MSPM_AES_ADV_CTRL_CCMM			GENMASK(24, 22)
#define MSPM_AES_ADV_CTRL_OFB_GCM_CCM_CONT	BIT(26)
#define MSPM_AES_ADV_CTRL_SAVE_CNTXT		BIT(29)
#define MSPM_AES_ADV_CTRL_SAVED_CNTXT_RDY	BIT(30)

#define MSPM_AES_ADV_CTRL_GCM_AUTO_GHASH	FIELD_PREP(MSPM_AES_ADV_CTRL_GCM, 0x3)
#define MSPM_AES_ADV_CTRL_CTR_WIDTH_32		FIELD_PREP(MSPM_AES_ADV_CTRL_CTR_WIDTH, 0x0)
#define MSPM_AES_ADV_CTRL_CTR_WIDTH_64		FIELD_PREP(MSPM_AES_ADV_CTRL_CTR_WIDTH, 0x1)
#define MSPM_AES_ADV_CTRL_CTR_WIDTH_96		FIELD_PREP(MSPM_AES_ADV_CTRL_CTR_WIDTH, 0x2)
#define MSPM_AES_ADV_CTRL_CTR_WIDTH_128		FIELD_PREP(MSPM_AES_ADV_CTRL_CTR_WIDTH, 0x3)
#define MSPM_AES_ADV_CTRL_KEYSIZE_128		FIELD_PREP(MSPM_AES_ADV_CTRL_KEYSIZE, 0x1)
#define MSPM_AES_ADV_CTRL_KEYSIZE_256		FIELD_PREP(MSPM_AES_ADV_CTRL_KEYSIZE, 0x3)

#define AES_HW_CAPS	(CAP_RAW_KEY | CAP_SEPARATE_IO_BUFS | CAP_SYNC_OPS | CAP_NO_IV_PREFIX)

#define AES_BLOCK_SIZE				16
#define AES_BLOCK_WORDS				(AES_BLOCK_SIZE / 4)

/*
 * CCM IV block = flags (1 byte) || nonce || counter.
 * The counter field is L bytes wide (2..8), so the nonce takes the remaining
 * AES_BLOCK_SIZE - 1 - L bytes.
 * The hardware wants L - 1 in both the IV flags byte and CTRL.CCML.
 * CTRL.CCMM holds the tag length M as (M / 2) - 1, M being even, 4..16.
 */
#define MSPM_AES_ADV_GCM_NONCE_LEN		(AES_BLOCK_SIZE - sizeof(uint32_t))
#define MSPM_AES_ADV_CCM_TAG_LEN_MIN		4
#define MSPM_AES_ADV_CCM_FLAGS_LEN		1
#define MSPM_AES_ADV_CCM_L_MIN			2
#define MSPM_AES_ADV_CCM_L_MAX			8
#define MSPM_AES_ADV_CCM_NONCE_LEN_MIN						\
			(AES_BLOCK_SIZE - MSPM_AES_ADV_CCM_FLAGS_LEN - MSPM_AES_ADV_CCM_L_MAX)
#define MSPM_AES_ADV_CCM_NONCE_LEN_MAX						\
			(AES_BLOCK_SIZE - MSPM_AES_ADV_CCM_FLAGS_LEN - MSPM_AES_ADV_CCM_L_MIN)
#define MSPM_AES_ADV_CCM_L(nonce_len)						\
			(AES_BLOCK_SIZE - MSPM_AES_ADV_CCM_FLAGS_LEN - (nonce_len))
#define MSPM_AES_ADV_CCM_IV_FLAGS(nonce_len)					\
			(MSPM_AES_ADV_CCM_L(nonce_len) - 1)
#define MSPM_AES_ADV_CTRL_CCML_VAL(nonce_len)					\
			FIELD_PREP(MSPM_AES_ADV_CTRL_CCML, MSPM_AES_ADV_CCM_IV_FLAGS(nonce_len))
#define MSPM_AES_ADV_CTRL_CCMM_VAL(tag_len)					\
			FIELD_PREP(MSPM_AES_ADV_CTRL_CCMM, (tag_len) / 2 - 1)

/*
 * The block cycle for AES module is 300 cycles (MSPM0_AES_BLOCK_CYC)
 * AES_BLOCK_TIMEOUT applies a safety margin i.e. 300 << 1 = 600 cycles
 * K_CYC(AES_BLOCK_TIMEOUT) converts this cycle count to a timeout
 * period in system ticks AES_SEM_TIMEOUT.
 */
#define MSPM_AES_ADV_BLOCK_CYC			300
#define AES_BLOCK_TIMEOUT			(MSPM_AES_ADV_BLOCK_CYC << 1)
#define AES_WAIT_TIMEOUT			K_USEC(10)
#define AES_SEM_TIMEOUT				K_CYC(AES_BLOCK_TIMEOUT)

struct crypto_mspm_aes_adv_config {
	mm_reg_t base;
	void (*irq_config_func)(const struct device *dev);
};

struct mspm_aes_adv_session {
	uint32_t keylen;
	uint32_t aesconfig;
	enum cipher_op op;
	bool in_use;
};

struct crypto_mspm_aes_adv_data {
	struct mspm_aes_adv_session sessions[CONFIG_CRYPTO_MSPM0_MAX_SESSION];
	struct k_mutex device_mutex;
	struct k_sem aes_done;
};

static void aes_adv_load_words(mm_reg_t reg, const uint8_t *ptr, uint8_t len)
{
	for (uint8_t i = 0; i < len; i++) {
		sys_write32(sys_get_le32(ptr), reg + 4 * i);
		ptr += 4;
	}
}

static void aes_adv_read_words(mm_reg_t reg, uint8_t *ptr, uint8_t len)
{
	for (uint8_t i = 0; i < len; i++) {
		sys_put_le32(sys_read32(reg + 4 * i), ptr);
		ptr += 4;
	}
}

static int aes_adv_load_key(mm_reg_t base, const uint8_t *key, uint32_t keylen)
{
	uint8_t num_words;

	switch (keylen) {
	case MSPM_AES_ADV_CTRL_KEYSIZE_128:
		num_words = AES_BLOCK_WORDS;
		break;
	case MSPM_AES_ADV_CTRL_KEYSIZE_256:
		num_words = AES_BLOCK_WORDS * 2;
		break;
	default:
		LOG_ERR("Invalid key length");
		return -EINVAL;
	}

	aes_adv_load_words(base + MSPM_AES_ADV_KEY(0), key, num_words);

	return 0;
}

static void aes_adv_load_iv(mm_reg_t base, const uint8_t *iv)
{
	aes_adv_load_words(base + MSPM_AES_ADV_IV(0), iv, AES_BLOCK_WORDS);
}

/*
 * aead_pkt is NULL for the block modes, which need non-empty, block aligned data.
 * AEAD data need not be block aligned, and an AEAD request may carry only AAD.
 */
static int validate_pkt(struct cipher_pkt *pkt, struct cipher_aead_pkt *aead_pkt)
{
	if (pkt == NULL) {
		LOG_ERR("Invalid packet");
		return -EINVAL;
	}

	if (aead_pkt != NULL) {
		if (aead_pkt->tag == NULL) {
			LOG_ERR("NULL tag buffer");
			return -EINVAL;
		}

		if (pkt->in_len == 0 && aead_pkt->ad_len == 0) {
			LOG_ERR("Empty AEAD request");
			return -EINVAL;
		}

		if (aead_pkt->ad_len != 0 && aead_pkt->ad == NULL) {
			LOG_ERR("NULL AAD buffer");
			return -EINVAL;
		}
	} else if (pkt->in_len == 0 || (pkt->in_len % AES_BLOCK_SIZE) != 0) {
		LOG_ERR("Invalid input length");
		return -EINVAL;
	}

	if (pkt->in_len != 0 && (pkt->in_buf == NULL || pkt->out_buf == NULL)) {
		LOG_ERR("NULL data buffers");
		return -EINVAL;
	}

	if (pkt->out_buf_max < pkt->in_len) {
		LOG_ERR("Output buffer too small");
		return -EINVAL;
	}

	return 0;
}

static int aes_hw_init(struct cipher_ctx *ctx)
{
	const struct device *dev = ctx->device;
	const struct crypto_mspm_aes_adv_config *config = dev->config;
	struct mspm_aes_adv_session *session = ctx->drv_sessn_state;
	int ret;

	ret = aes_adv_load_key(config->base, ctx->key.bit_stream, session->keylen);
	if (ret != 0) {
		LOG_ERR("AES ADV HW init setkey failed : %d", ret);
		return ret;
	}

	sys_write32(session->aesconfig | session->keylen, config->base + MSPM_AES_ADV_CTRL);

	/* Clear any stale interrupts generated while writing to ctrl */
	sys_write32(MSPM_AES_ADV_ICLR_INT_MASK, config->base + MSPM_AES_ADV_CPUINT_ICLR);

	return 0;
}

/* ECB, CBC, OFB and CTR(block operations) share one flow,
 * they only differ in the IV loaded (none for ECB).
 */
static int aes_adv_block_op(struct cipher_ctx *ctx, struct cipher_pkt *pkt, const uint8_t *iv)
{
	const struct device *dev = ctx->device;
	const struct crypto_mspm_aes_adv_config *config = dev->config;
	struct mspm_aes_adv_session *session = ctx->drv_sessn_state;
	struct crypto_mspm_aes_adv_data *data = dev->data;
	int bytes_processed = 0;
	int ret;

	if (session == NULL || !session->in_use) {
		LOG_ERR("Invalid session");
		return -EINVAL;
	}

	ret = validate_pkt(pkt, NULL);
	if (ret != 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->device_mutex, AES_WAIT_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	k_sem_reset(&data->aes_done);

	ret = aes_hw_init(ctx);
	if (ret != 0) {
		goto cleanup;
	}

	if (iv != NULL) {
		aes_adv_load_iv(config->base, iv);
	}

	sys_write32(pkt->in_len, config->base + MSPM_AES_ADV_C_LENGTH(0));

	do {
		/* enable interrupt before writing data for next block */
		sys_set_bits(config->base + MSPM_AES_ADV_CPUINT_IMASK,
			     MSPM_AES_ADV_IMASK_OUTPUTRDY_MASK);
		aes_adv_load_words(config->base + MSPM_AES_ADV_DATA(0),
				   &pkt->in_buf[bytes_processed], AES_BLOCK_WORDS);

		/* wait for AES operation completion */
		ret = k_sem_take(&data->aes_done, AES_SEM_TIMEOUT);
		if (ret != 0) {
			break;
		}

		aes_adv_read_words(config->base + MSPM_AES_ADV_DATA(0),
				   &pkt->out_buf[bytes_processed], AES_BLOCK_WORDS);

		bytes_processed += AES_BLOCK_SIZE;
	} while (bytes_processed < pkt->in_len);

cleanup:
	if (ret != 0 && bytes_processed < pkt->in_len) {
		LOG_ERR("aborted after %d/%d bytes (ret : %d)", bytes_processed, pkt->in_len, ret);
	}
	pkt->out_len = bytes_processed;
	k_mutex_unlock(&data->device_mutex);

	return ret;
}

static int crypto_aes_adv_ecb_op(struct cipher_ctx *ctx, struct cipher_pkt *pkt)
{
	return aes_adv_block_op(ctx, pkt, NULL);
}

static int crypto_aes_adv_cbc_op(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	if (iv == NULL) {
		LOG_ERR("Iv input is invalid");
		return -EINVAL;
	}

	return aes_adv_block_op(ctx, pkt, iv);
}

static int crypto_aes_adv_ofb_op(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	if (iv == NULL) {
		LOG_ERR("Iv input is invalid");
		return -EINVAL;
	}

	return aes_adv_block_op(ctx, pkt, iv);
}

static int crypto_aes_adv_cfb_op(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	if (iv == NULL) {
		LOG_ERR("Iv input is invalid");
		return -EINVAL;
	}

	return aes_adv_block_op(ctx, pkt, iv);
}

static int crypto_aes_adv_ctr_op(struct cipher_ctx *ctx, struct cipher_pkt *pkt, uint8_t *iv)
{
	/* iv_length = aes_block_size - ctr_len */
	const size_t iv_len = AES_BLOCK_SIZE - ctx->mode_params.ctr_info.ctr_len / BITS_PER_BYTE;
	uint8_t counter[AES_BLOCK_SIZE] = {0};

	if (iv == NULL && iv_len != 0) {
		LOG_ERR("Iv input is invalid");
		return -EINVAL;
	}

	/* The hardware increments the counter itself, it starts at zero */
	memcpy(counter, iv, iv_len);

	return aes_adv_block_op(ctx, pkt, counter);
}

/* GCM and CCM share the flow, Only the IV differs. */
static int crypto_aes_aead_op(struct cipher_ctx *ctx, struct cipher_aead_pkt *aead_pkt,
			      const uint8_t *iv, uint16_t tag_len)
{
	const struct device *dev = ctx->device;
	const struct crypto_mspm_aes_adv_config *config = dev->config;
	struct mspm_aes_adv_session *session = ctx->drv_sessn_state;
	struct crypto_mspm_aes_adv_data *data = dev->data;
	uint8_t tag[AES_BLOCK_SIZE], scratch[AES_BLOCK_SIZE];
	uint32_t aad_processed = 0;
	int bytes_processed = 0;
	int ret;

	if (session == NULL || !session->in_use) {
		LOG_ERR("Invalid session");
		return -EINVAL;
	}

	ret = validate_pkt(aead_pkt != NULL ? aead_pkt->pkt : NULL, aead_pkt);
	if (ret != 0) {
		return ret;
	}

	ret = k_mutex_lock(&data->device_mutex, AES_WAIT_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	k_sem_reset(&data->aes_done);

	ret = aes_hw_init(ctx);
	if (ret != 0) {
		goto cleanup;
	}

	/* Load gcmccm_tag registers with 0 */
	memset(tag, 0, sizeof(tag));
	aes_adv_load_words(config->base + MSPM_AES_ADV_GCMCCM_TAG(0), tag, AES_BLOCK_WORDS);

	aes_adv_load_iv(config->base, iv);

	sys_write32(aead_pkt->pkt->in_len, config->base + MSPM_AES_ADV_C_LENGTH(0));
	sys_write32(aead_pkt->ad_len, config->base + MSPM_AES_ADV_AAD_LENGTH);

	/* AAD is fed first, then data, each is zero padded to 128 bits */
	do {
		bool is_aad = aad_processed < aead_pkt->ad_len;
		const uint8_t *src = is_aad ? &aead_pkt->ad[aad_processed]
					    : &aead_pkt->pkt->in_buf[bytes_processed];
		uint32_t len = is_aad ? MIN(AES_BLOCK_SIZE, aead_pkt->ad_len - aad_processed)
				      : MIN(AES_BLOCK_SIZE,
					    aead_pkt->pkt->in_len - bytes_processed);

		memset(scratch, 0, sizeof(scratch));
		memcpy(scratch, src, len);

		/* AAD blocks give no output, so wait for the engine to accept the next input */
		sys_set_bits(config->base + MSPM_AES_ADV_CPUINT_IMASK,
			     is_aad ? MSPM_AES_ADV_IMASK_INPUTRDY_MASK
				    : MSPM_AES_ADV_IMASK_OUTPUTRDY_MASK);
		aes_adv_load_words(config->base + MSPM_AES_ADV_DATA(0), scratch, AES_BLOCK_WORDS);

		/* wait for AES operation completion */
		ret = k_sem_take(&data->aes_done, AES_SEM_TIMEOUT);
		if (ret != 0) {
			goto cleanup;
		}

		if (is_aad) {
			aad_processed += len;
			continue;
		}

		aes_adv_read_words(config->base + MSPM_AES_ADV_DATA(0), scratch, AES_BLOCK_WORDS);
		memcpy(&aead_pkt->pkt->out_buf[bytes_processed], scratch, len);

		bytes_processed += len;
	} while (aad_processed < aead_pkt->ad_len || bytes_processed < aead_pkt->pkt->in_len);

	/* Tag is ready once the context is saved, TRM suggests polling for it */
	if (!WAIT_FOR(sys_read32(config->base + MSPM_AES_ADV_CTRL) &
		      MSPM_AES_ADV_CTRL_SAVED_CNTXT_RDY, 100, k_busy_wait(1))) {
		ret = -ETIMEDOUT;
		goto cleanup;
	}

	aes_adv_read_words(config->base + MSPM_AES_ADV_TAG(0), tag, AES_BLOCK_WORDS);

	if (session->op == CRYPTO_CIPHER_OP_ENCRYPT) {
		memcpy(aead_pkt->tag, tag, tag_len);
	} else {
		uint8_t diff = 0;

		for (uint16_t i = 0; i < tag_len; i++) {
			diff |= tag[i] ^ aead_pkt->tag[i];
		}

		if (diff != 0) {
			LOG_ERR("Tag mismatch");
			memset(aead_pkt->pkt->out_buf, 0, aead_pkt->pkt->in_len);
			bytes_processed = 0;
			ret = -EFAULT;
		}
	}

cleanup:
	if (ret != 0 && bytes_processed < aead_pkt->pkt->in_len) {
		LOG_ERR("aborted after %d/%d bytes (ret : %d)", bytes_processed,
			aead_pkt->pkt->in_len, ret);
	}
	aead_pkt->pkt->out_len = bytes_processed;
	k_mutex_unlock(&data->device_mutex);

	return ret;
}

static int crypto_aes_adv_gcm_op(struct cipher_ctx *ctx, struct cipher_aead_pkt *aead_pkt,
			     uint8_t *nonce)
{
	uint8_t counter[AES_BLOCK_SIZE] = {0};

	/* Y0 = nonce || 0x00000001 */
	memcpy(counter, nonce, AES_BLOCK_SIZE - sizeof(uint32_t));
	sys_put_be32(1U, &counter[12]);

	return crypto_aes_aead_op(ctx, aead_pkt, counter, ctx->mode_params.gcm_info.tag_len);
}

static int crypto_aes_adv_ccm_op(struct cipher_ctx *ctx, struct cipher_aead_pkt *aead_pkt,
			     uint8_t *nonce)
{
	const uint16_t nonce_len = ctx->mode_params.ccm_info.nonce_len;
	uint8_t iv[AES_BLOCK_SIZE] = {0};

	/* IV = flags (L - 1) || nonce || counter, the counter starts at zero */
	iv[0] = MSPM_AES_ADV_CCM_IV_FLAGS(nonce_len);
	memcpy(&iv[MSPM_AES_ADV_CCM_FLAGS_LEN], nonce, nonce_len);

	return crypto_aes_aead_op(ctx, aead_pkt, iv, ctx->mode_params.ccm_info.tag_len);
}

static void crypto_mspm_aes_adv_isr(const struct device *dev)
{
	const struct crypto_mspm_aes_adv_config *config = dev->config;
	struct crypto_mspm_aes_adv_data *data = dev->data;

	/*
	 * Current interrupt is cleared by the hardware on reading IIDX register and the
	 * corresponding interrupt flag in RIS and MIS are cleared as well.
	 */
	switch (sys_read32(config->base + MSPM_AES_ADV_CPUINT_IIDX)) {
	case MSPM_AES_ADV_IIDX_OUTPUTRDY:
		sys_clear_bits(config->base + MSPM_AES_ADV_CPUINT_IMASK,
			       MSPM_AES_ADV_IMASK_OUTPUTRDY_MASK);
		k_sem_give(&data->aes_done);
		break;
	case MSPM_AES_ADV_IIDX_INPUTRDY:
		sys_clear_bits(config->base + MSPM_AES_ADV_CPUINT_IMASK,
			       MSPM_AES_ADV_IMASK_INPUTRDY_MASK);
		k_sem_give(&data->aes_done);
		break;
	case MSPM_AES_ADV_IIDX_CTXRDY:
		k_sem_give(&data->aes_done);
		break;
	default:
		break;
	}
}

static int aes_session_setup(const struct device *dev, struct cipher_ctx *ctx,
			     enum cipher_algo algo, enum cipher_mode mode, enum cipher_op op)
{
	struct crypto_mspm_aes_adv_data *data = dev->data;
	struct mspm_aes_adv_session *session = NULL;
	uint32_t keylen, aesconfig;
	uint16_t nonce_len, tag_len;
	uint32_t dir = (op == CRYPTO_CIPHER_OP_ENCRYPT) ? MSPM_AES_ADV_CTRL_DIR : 0;
	int ret;

	if (algo != CRYPTO_CIPHER_ALGO_AES || ctx == NULL || ctx->key.bit_stream == NULL) {
		return -EINVAL;
	}

	if (ctx->flags & ~(AES_HW_CAPS)) {
		return -ENOTSUP;
	}

	if (ctx->keylen == 16U) {
		keylen = MSPM_AES_ADV_CTRL_KEYSIZE_128;
	} else if (ctx->keylen == 32U) {
		keylen = MSPM_AES_ADV_CTRL_KEYSIZE_256;
	} else {
		LOG_ERR("key size is not supported");
		return -EINVAL;
	}

	switch (mode) {
	case CRYPTO_CIPHER_MODE_ECB:
		aesconfig = dir;
		ctx->ops.block_crypt_hndlr = crypto_aes_adv_ecb_op;
		break;

	case CRYPTO_CIPHER_MODE_CBC:
		if (!(ctx->flags & CAP_NO_IV_PREFIX)) {
			LOG_ERR("CBC requires CAP_NO_IV_PREFIX");
			return -ENOTSUP;
		}

		aesconfig = dir | MSPM_AES_ADV_CTRL_CBC;
		ctx->ops.cbc_crypt_hndlr = crypto_aes_adv_cbc_op;
		break;

	case CRYPTO_CIPHER_MODE_OFB:
		aesconfig = dir | MSPM_AES_ADV_CTRL_OFB_GCM_CCM_CONT;
		ctx->ops.ofb_crypt_hndlr = crypto_aes_adv_ofb_op;
		break;

	case CRYPTO_CIPHER_MODE_CFB:
		/* CTR_WIDTH is left at 0 for the 128 bit feedback width (CFB-128) */
		aesconfig = dir | MSPM_AES_ADV_CTRL_CFB;
		ctx->ops.cfb_crypt_hndlr = crypto_aes_adv_cfb_op;
		break;

	case CRYPTO_CIPHER_MODE_CTR:
		aesconfig = dir | MSPM_AES_ADV_CTRL_CTR;

		/* hardware supports 32, 64, 96 and 128 bit counters */
		switch (ctx->mode_params.ctr_info.ctr_len) {
		case 32:
			aesconfig |= MSPM_AES_ADV_CTRL_CTR_WIDTH_32;
			break;
		case 64:
			aesconfig |= MSPM_AES_ADV_CTRL_CTR_WIDTH_64;
			break;
		case 96:
			aesconfig |= MSPM_AES_ADV_CTRL_CTR_WIDTH_96;
			break;
		case 128:
			aesconfig |= MSPM_AES_ADV_CTRL_CTR_WIDTH_128;
			break;
		default:
			LOG_ERR("Unsupported CTR counter length: %u bytes",
				ctx->mode_params.ctr_info.ctr_len);
			return -EINVAL;
		}

		ctx->ops.ctr_crypt_hndlr = crypto_aes_adv_ctr_op;
		break;

	case CRYPTO_CIPHER_MODE_GCM:
		nonce_len = ctx->mode_params.gcm_info.nonce_len;
		tag_len = ctx->mode_params.gcm_info.tag_len;

		/* Autonomous GCM takes a 96 bit nonce, the tag is cut from the 16 byte result */
		if (nonce_len != MSPM_AES_ADV_GCM_NONCE_LEN ||
		    !IN_RANGE(tag_len, 1, AES_BLOCK_SIZE)) {
			LOG_ERR("Invalid GCM nonce or tag length");
			return -EINVAL;
		}

		aesconfig = dir | MSPM_AES_ADV_CTRL_CTR | MSPM_AES_ADV_CTRL_GCM_AUTO_GHASH |
			    MSPM_AES_ADV_CTRL_SAVE_CNTXT;
		ctx->ops.gcm_crypt_hndlr = crypto_aes_adv_gcm_op;
		break;

	case CRYPTO_CIPHER_MODE_CCM:
		nonce_len = ctx->mode_params.ccm_info.nonce_len;
		tag_len = ctx->mode_params.ccm_info.tag_len;

		/* The tag length M must be even */
		if (!IN_RANGE(nonce_len, MSPM_AES_ADV_CCM_NONCE_LEN_MIN,
			      MSPM_AES_ADV_CCM_NONCE_LEN_MAX) ||
		    !IN_RANGE(tag_len, MSPM_AES_ADV_CCM_TAG_LEN_MIN, AES_BLOCK_SIZE) ||
		    (tag_len % 2) != 0) {
			LOG_ERR("Invalid CCM nonce or tag length");
			return -EINVAL;
		}

		/* CTR_WIDTH must cover the L byte counter field, 64 bits covers the maximum */
		aesconfig = dir | MSPM_AES_ADV_CTRL_CTR | MSPM_AES_ADV_CTRL_CCM |
			    MSPM_AES_ADV_CTRL_SAVE_CNTXT | MSPM_AES_ADV_CTRL_CTR_WIDTH_64 |
			    MSPM_AES_ADV_CTRL_CCML_VAL(nonce_len) |
			    MSPM_AES_ADV_CTRL_CCMM_VAL(tag_len);
		ctx->ops.ccm_crypt_hndlr = crypto_aes_adv_ccm_op;
		break;

	default:
		LOG_ERR("Mode Not Supported");
		return -EINVAL;
	}

	ret = k_mutex_lock(&data->device_mutex, AES_WAIT_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	for (uint8_t session_num = 0; session_num < ARRAY_SIZE(data->sessions); session_num++) {
		if (!data->sessions[session_num].in_use) {
			LOG_INF("Claiming session %d", session_num);
			session = &data->sessions[session_num];
			session->in_use = true;
			break;
		}
	}

	if (session == NULL) {
		LOG_ERR("All session in use");
		ret = -EBUSY;
		goto out;
	}

	session->aesconfig = aesconfig;
	session->keylen = keylen;
	session->op = op;
	ctx->drv_sessn_state = session;
	ctx->ops.cipher_mode = mode;
	ctx->device = dev;
out:
	k_mutex_unlock(&data->device_mutex);
	return ret;
}

static int aes_session_free(const struct device *dev, struct cipher_ctx *ctx)
{
	struct crypto_mspm_aes_adv_data *data = dev->data;
	struct mspm_aes_adv_session *session;
	int ret;

	if (ctx == NULL) {
		return -EINVAL;
	}

	session = ctx->drv_sessn_state;

	ret = k_mutex_lock(&data->device_mutex, AES_WAIT_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	if (session == NULL || !session->in_use) {
		LOG_ERR("Session already free!");
		ret = -EINVAL;
		goto out;
	}

	session->in_use = false;
	ctx->drv_sessn_state = NULL;
	ctx->device = NULL;
out:
	k_mutex_unlock(&data->device_mutex);
	return ret;
}

static int aes_query_caps(const struct device *dev)
{
	ARG_UNUSED(dev);
	return AES_HW_CAPS;
}

static int crypto_mspm_aes_adv_init(const struct device *dev)
{
	const struct crypto_mspm_aes_adv_config *config = dev->config;

	if (!(sys_read32(config->base + MSPM_AES_ADV_PWREN) & MSPM_AES_ADV_PWREN_MASK)) {
		sys_write32(MSPM_AES_ADV_PWREN_KEY | MSPM_AES_ADV_PWREN_MASK,
			    config->base + MSPM_AES_ADV_PWREN);
	}

	msp_delay_peripheral_startup();

	/* disable interrupt */
	sys_clear_bits(config->base + MSPM_AES_ADV_CPUINT_IMASK, MSPM_AES_ADV_IMASK_INT_MASK);

	/* clear interrupt status regs */
	sys_write32(MSPM_AES_ADV_ICLR_INT_MASK, config->base + MSPM_AES_ADV_CPUINT_ICLR);

	config->irq_config_func(dev);

	return 0;
}

static DEVICE_API(crypto, crypto_mspm_aes_adv_funcs) = {
	.cipher_begin_session = aes_session_setup,
	.cipher_free_session = aes_session_free,
	.query_hw_caps = aes_query_caps,
};

#define MSPM_AES_ADV_DEFINE(n)									\
												\
	static void crypto_mspm_aes_adv_irq_config_##n(const struct device *dev)		\
	{											\
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), crypto_mspm_aes_adv_isr,	\
			    DEVICE_DT_INST_GET(n), 0);						\
		irq_enable(DT_INST_IRQN(n));							\
	}											\
												\
	static const struct crypto_mspm_aes_adv_config crypto_aes_adv_config_##n = {		\
		.base = DT_INST_REG_ADDR(n),							\
		.irq_config_func = crypto_mspm_aes_adv_irq_config_##n,				\
	};											\
												\
	static struct crypto_mspm_aes_adv_data crypto_aes_adv_data_##n = {			\
		.device_mutex = Z_MUTEX_INITIALIZER(crypto_aes_adv_data_##n.device_mutex),	\
		.aes_done = Z_SEM_INITIALIZER(crypto_aes_adv_data_##n.aes_done, 0, 1),		\
	};											\
												\
	DEVICE_DT_INST_DEFINE(n, crypto_mspm_aes_adv_init, NULL, &crypto_aes_adv_data_##n,	\
			      &crypto_aes_adv_config_##n, POST_KERNEL,				\
			      CONFIG_CRYPTO_INIT_PRIORITY, &crypto_mspm_aes_adv_funcs);

DT_INST_FOREACH_STATUS_OKAY(MSPM_AES_ADV_DEFINE)
