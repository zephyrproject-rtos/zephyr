/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "hal/ccm.h"
#include "hal/ecb.h"

#include "pdu_df.h"
#include "pdu_vendor.h"
#include "pdu.h"

#include "lll_ccm.h"

#define CCM_BLOCK_SIZE 16U
#define CCM_NONCE_SIZE 13U

/* Flags of the B0 block: Adata, a 4 octet MIC (M' = 1) and a 2 octet length
 * (L' = 1), and of the A blocks: L' = 1 (RFC 3610).
 */
#define CCM_B0_FLAGS (BIT(6) | BIT(3) | BIT(0))
#define CCM_A_FLAGS  BIT(0)

static void ccm_nonce(const struct ccm *cnf, uint8_t nonce[CCM_NONCE_SIZE])
{
	sys_put_le32((uint32_t)cnf->counter, &nonce[0]);
	nonce[4] = ((cnf->counter >> 32) & BIT_MASK(7)) | (cnf->direction << 7);
	(void)memcpy(&nonce[5], cnf->iv, sizeof(cnf->iv));
}

static void block_xor(uint8_t *dst, const uint8_t *src, uint8_t len)
{
	for (uint8_t i = 0U; i < len; i++) {
		dst[i] ^= src[i];
	}
}

/* Key stream block Si (RFC 3610) */
static void ccm_key_stream(const struct ccm *cnf, const uint8_t nonce[CCM_NONCE_SIZE], uint16_t i,
			   uint8_t s[CCM_BLOCK_SIZE])
{
	uint8_t a[CCM_BLOCK_SIZE];

	a[0] = CCM_A_FLAGS;
	(void)memcpy(&a[1], nonce, CCM_NONCE_SIZE);
	sys_put_be16(i, &a[1U + CCM_NONCE_SIZE]);
	(void)ecb_encrypt_be(cnf->key, a, s);
}

/* Apply the key stream blocks S1 to Sn to the payload in place */
static void ccm_ctr(const struct ccm *cnf, const uint8_t nonce[CCM_NONCE_SIZE], uint8_t *payload,
		    uint8_t len)
{
	uint8_t s[CCM_BLOCK_SIZE];

	for (uint16_t off = 0U; off < len; off += CCM_BLOCK_SIZE) {
		ccm_key_stream(cnf, nonce, (off / CCM_BLOCK_SIZE) + 1U, s);
		block_xor(&payload[off], s, MIN(CCM_BLOCK_SIZE, len - off));
	}
}

static void ccm_mic(const struct ccm *cnf, const uint8_t nonce[CCM_NONCE_SIZE], uint8_t hdr,
		    uint8_t hdr_mask, const uint8_t *payload, uint8_t len,
		    uint8_t mic[PDU_MIC_SIZE])
{
	uint8_t blk[CCM_BLOCK_SIZE];
	uint8_t x[CCM_BLOCK_SIZE];

	/* B0: flags, nonce and payload length */
	blk[0] = CCM_B0_FLAGS;
	(void)memcpy(&blk[1], nonce, CCM_NONCE_SIZE);
	sys_put_be16(len, &blk[1U + CCM_NONCE_SIZE]);
	(void)ecb_encrypt_be(cnf->key, blk, x);

	/* B1: the masked header is the additional authenticated data */
	(void)memset(blk, 0, sizeof(blk));
	sys_put_be16(sizeof(hdr), &blk[0]);
	blk[2] = hdr & hdr_mask;
	block_xor(x, blk, sizeof(x));
	(void)ecb_encrypt_be(cnf->key, x, x);

	for (uint16_t off = 0U; off < len; off += CCM_BLOCK_SIZE) {
		block_xor(x, &payload[off], MIN(CCM_BLOCK_SIZE, len - off));
		(void)ecb_encrypt_be(cnf->key, x, x);
	}

	/* S0 encrypts the MIC */
	ccm_key_stream(cnf, nonce, 0U, blk);
	for (uint8_t i = 0U; i < PDU_MIC_SIZE; i++) {
		mic[i] = x[i] ^ blk[i];
	}
}

void lll_ccm_encrypt(const struct ccm *cnf, uint8_t hdr_mask, const struct pdu_data *pdu,
		     struct pdu_data *out)
{
	uint8_t nonce[CCM_NONCE_SIZE];
	uint8_t len = pdu->len;

	(void)memcpy(out, pdu, offsetof(struct pdu_data, lldata) + len);

	if (len == 0U) {
		return;
	}

	ccm_nonce(cnf, nonce);
	ccm_mic(cnf, nonce, *(const uint8_t *)pdu, hdr_mask, pdu->lldata, len, &out->lldata[len]);
	ccm_ctr(cnf, nonce, out->lldata, len);
	out->len = len + PDU_MIC_SIZE;
}

bool lll_ccm_decrypt(const struct ccm *cnf, uint8_t hdr_mask, const struct pdu_data *pdu,
		     struct pdu_data *out)
{
	uint8_t nonce[CCM_NONCE_SIZE];
	uint8_t mic[PDU_MIC_SIZE];
	uint8_t len;

	if (pdu->len == 0U) {
		(void)memcpy(out, pdu, offsetof(struct pdu_data, lldata));

		return true;
	}

	if (pdu->len <= PDU_MIC_SIZE) {
		return false;
	}

	len = pdu->len - PDU_MIC_SIZE;
	(void)memcpy(out, pdu, offsetof(struct pdu_data, lldata) + len);
	out->len = len;

	ccm_nonce(cnf, nonce);
	ccm_ctr(cnf, nonce, out->lldata, len);
	ccm_mic(cnf, nonce, *(const uint8_t *)pdu, hdr_mask, out->lldata, len, mic);

	return memcmp(mic, &pdu->lldata[len], PDU_MIC_SIZE) == 0;
}

#if defined(CONFIG_BT_CTLR_TEST)
int lll_ccm_ut(void)
{
	/* LL_START_ENC_RSP in both directions, from the encryption sample data
	 * of the Core Specification (Vol 6, Part C, Section 1)
	 */
	static const struct {
		uint8_t direction;
		uint8_t sn;
		uint8_t enc[1U + PDU_MIC_SIZE];
	} vectors[] = {
		{1U, 1U, {0x9f, 0xcd, 0xa7, 0xf4, 0x48}},
		{0U, 0U, {0xa3, 0x4c, 0x13, 0xa4, 0x15}},
	};
	static struct pdu_data clear;
	static struct pdu_data enc;
	static struct pdu_data dec;
	struct ccm cnf = {
		.key = {0x99, 0xad, 0x1b, 0x52, 0x26, 0xa3, 0x7e, 0x3e, 0x05, 0x8e, 0x3b, 0x8e,
			0x27, 0xc2, 0xc6, 0x66},
		.iv = {0x24, 0xab, 0xdc, 0xba, 0xbe, 0xba, 0xaf, 0xde},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(vectors); i++) {
		cnf.counter = 0U;
		cnf.direction = vectors[i].direction;

		clear.ll_id = PDU_DATA_LLID_CTRL;
		clear.nesn = 1U;
		clear.sn = vectors[i].sn;
		clear.len = 1U;
		clear.llctrl.opcode = PDU_DATA_LLCTRL_TYPE_START_ENC_RSP;

		lll_ccm_encrypt(&cnf, LLL_CCM_HDR_MASK_DC, &clear, &enc);
		if ((enc.len != sizeof(vectors[i].enc)) ||
		    (memcmp(enc.lldata, vectors[i].enc, sizeof(vectors[i].enc)) != 0)) {
			return -EINVAL;
		}

		if (!lll_ccm_decrypt(&cnf, LLL_CCM_HDR_MASK_DC, &enc, &dec) ||
		    (dec.len != clear.len) || (dec.llctrl.opcode != clear.llctrl.opcode)) {
			return -EINVAL;
		}

		/* A PDU with a wrong MIC is rejected */
		enc.lldata[clear.len] ^= BIT(0);
		if (lll_ccm_decrypt(&cnf, LLL_CCM_HDR_MASK_DC, &enc, &dec)) {
			return -EINVAL;
		}
	}

	return 0;
}
#endif /* CONFIG_BT_CTLR_TEST */
