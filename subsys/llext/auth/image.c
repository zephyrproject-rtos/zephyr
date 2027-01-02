/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* MCUboot image header and TLV parsing, independent of the ELF payload */

#include <string.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/toolchain.h>
#include <zephyr/sys/util.h>

#include "auth_priv.h"
#include "../llext_priv.h"

#define SEEN_VID BIT(0)
#define SEEN_CID BIT(1)
#define SEEN_CNT BIT(2)
#define SEEN_ABI BIT(3)

/* SEQUENCE of two INTEGERs, each at least tag, length and one byte */
#define ECDSA_SIG_MIN_LEN   8U
#define ECDSA_SIG_MAX_LEN   128U
#define RSA2048_SIG_LEN     PSA_BITS_TO_BYTES(2048U)
#define RSA3072_SIG_LEN     PSA_BITS_TO_BYTES(3072U)
#define ABI_TLV_LEN         4U
#define ABI_MINOR_OFF       2U
/* First type of the TLV range MCUboot leaves to vendors */
#define TLV_VENDOR_MIN      0xa0U

#define DER_TAG_INTEGER     0x02U
#define DER_TAG_SEQUENCE    0x30U
/* Tag and short-form length */
#define DER_HDR_LEN         2U
/* Long-form length flag, and the sign bit of an INTEGER */
#define DER_HIGH_BIT        0x80U

BUILD_ASSERT((CONFIG_LLEXT_AUTH_ABI_TLV_TAG & 0xffU) >= TLV_VENDOR_MIN,
	     "ABI TLV tag must be in the vendor-reserved range");

bool llext_auth_ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
	volatile uint8_t diff = 0U;

	for (size_t i = 0; i < len; i++) {
		diff |= a[i] ^ b[i];
	}

	return diff == 0U;
}

enum llext_auth_outcome llext_auth_parse_hdr(const uint8_t raw[LLEXT_AUTH_HDR_LEN],
					     struct llext_auth_hdr *hdr)
{
	if (memcmp(raw, llext_elf_magic, sizeof(llext_elf_magic)) == 0) {
		return LLEXT_AUTH_UNSIGNED;
	}

	if (sys_get_le32(&raw[0]) != LLEXT_AUTH_IMAGE_MAGIC) {
		return LLEXT_AUTH_FORMAT;
	}

	hdr->hdr_size = sys_get_le16(&raw[LLEXT_AUTH_HDR_SIZE_OFF]);
	hdr->prot_size = sys_get_le16(&raw[LLEXT_AUTH_PROT_SIZE_OFF]);
	hdr->img_size = sys_get_le32(&raw[LLEXT_AUTH_IMG_SIZE_OFF]);
	hdr->flags = sys_get_le32(&raw[LLEXT_AUTH_FLAGS_OFF]);

	if (hdr->hdr_size < LLEXT_AUTH_HDR_LEN) {
		return LLEXT_AUTH_FORMAT;
	}

	if (hdr->hdr_size > CONFIG_LLEXT_AUTH_MAX_HDR_SIZE ||
	    hdr->img_size > CONFIG_LLEXT_AUTH_MAX_PAYLOAD_SIZE ||
	    hdr->prot_size > CONFIG_LLEXT_AUTH_MAX_TLV_SIZE) {
		return LLEXT_AUTH_TOO_LARGE;
	}

	/* NON_BOOTABLE keeps MCUboot from booting an extension signed with a firmware key */
	if (hdr->img_size == 0U || hdr->prot_size < LLEXT_AUTH_TLV_INFO_LEN ||
	    hdr->flags != LLEXT_AUTH_F_NON_BOOTABLE) {
		return LLEXT_AUTH_FORMAT;
	}

	return LLEXT_AUTH_ACCEPTED;
}

enum llext_auth_outcome llext_auth_parse_tlv_info(const uint8_t raw[LLEXT_AUTH_TLV_INFO_LEN],
						  uint16_t magic, uint32_t *tot)
{
	if (sys_get_le16(&raw[0]) != magic) {
		return LLEXT_AUTH_FORMAT;
	}

	*tot = sys_get_le16(&raw[LLEXT_AUTH_TLV_LEN_OFF]);
	if (*tot < LLEXT_AUTH_TLV_INFO_LEN) {
		return LLEXT_AUTH_FORMAT;
	}

	if (*tot > CONFIG_LLEXT_AUTH_MAX_TLV_SIZE) {
		return LLEXT_AUTH_TOO_LARGE;
	}

	return LLEXT_AUTH_ACCEPTED;
}

/*
 * Read the TLV entry at *off and advance *off past it. An entry that overruns
 * the area is FORMAT, so a walk that ends without error ends exactly at the
 * end of the area.
 */
static enum llext_auth_outcome tlv_next(const uint8_t *buf, size_t len, size_t *off,
					uint16_t *type, uint16_t *tlv_len, const uint8_t **val)
{
	if (len - *off < LLEXT_AUTH_TLV_HDR_LEN) {
		return LLEXT_AUTH_FORMAT;
	}

	*type = sys_get_le16(&buf[*off]);
	*tlv_len = sys_get_le16(&buf[*off + LLEXT_AUTH_TLV_LEN_OFF]);
	if (len - *off - LLEXT_AUTH_TLV_HDR_LEN < *tlv_len) {
		return LLEXT_AUTH_FORMAT;
	}

	*val = &buf[*off + LLEXT_AUTH_TLV_HDR_LEN];
	*off += LLEXT_AUTH_TLV_HDR_LEN + *tlv_len;

	return LLEXT_AUTH_ACCEPTED;
}

static enum llext_auth_outcome check_area(const uint8_t *buf, size_t len, uint16_t magic)
{
	uint32_t tot;
	enum llext_auth_outcome ret;

	if (len < LLEXT_AUTH_TLV_INFO_LEN) {
		return LLEXT_AUTH_FORMAT;
	}

	ret = llext_auth_parse_tlv_info(buf, magic, &tot);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	return tot == len ? LLEXT_AUTH_ACCEPTED : LLEXT_AUTH_FORMAT;
}

static bool mark_seen(uint32_t *seen, uint32_t bit)
{
	if ((*seen & bit) != 0U) {
		return false;
	}

	*seen |= bit;
	return true;
}

enum llext_auth_outcome llext_auth_parse_prot(const uint8_t *buf, size_t len,
					      struct llext_auth_info *info, bool *has_abi,
					      bool *reserved)
{
	size_t off = LLEXT_AUTH_TLV_INFO_LEN;
	uint32_t seen = 0U;
	enum llext_auth_outcome ret;

	*has_abi = false;
	*reserved = false;

	ret = check_area(buf, len, LLEXT_AUTH_TLV_PROT_MAGIC);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	while (off < len) {
		uint16_t type;
		uint16_t tlv_len;
		const uint8_t *val;
		bool ok = true;

		ret = tlv_next(buf, len, &off, &type, &tlv_len, &val);
		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}

		switch (type) {
		case LLEXT_AUTH_TLV_UUID_VID:
			ok = mark_seen(&seen, SEEN_VID) && tlv_len == UUID_SIZE;
			if (ok) {
				memcpy(info->id.vid, val, UUID_SIZE);
			}
			break;
		case LLEXT_AUTH_TLV_UUID_CID:
			ok = mark_seen(&seen, SEEN_CID) && tlv_len == UUID_SIZE;
			if (ok) {
				memcpy(info->id.cid, val, UUID_SIZE);
			}
			break;
		case LLEXT_AUTH_TLV_SEC_CNT:
			ok = mark_seen(&seen, SEEN_CNT) && tlv_len == sizeof(uint32_t);
			if (ok) {
				info->counter = sys_get_le32(val);
			}
			break;
		case CONFIG_LLEXT_AUTH_ABI_TLV_TAG:
			ok = mark_seen(&seen, SEEN_ABI) && tlv_len == ABI_TLV_LEN;
			if (ok) {
				info->abi_major = sys_get_le16(&val[0]);
				info->abi_minor = sys_get_le16(&val[ABI_MINOR_OFF]);
				*has_abi = true;
			}
			break;
		default:
			*reserved = true;
			break;
		}

		if (!ok) {
			return LLEXT_AUTH_FORMAT;
		}
	}

	if ((seen & (SEEN_VID | SEEN_CID | SEEN_CNT)) != (SEEN_VID | SEEN_CID | SEEN_CNT)) {
		return LLEXT_AUTH_FORMAT;
	}

	return LLEXT_AUTH_ACCEPTED;
}

static bool sig_len_valid(uint16_t type, uint16_t len)
{
	switch (type) {
	case LLEXT_AUTH_TLV_ECDSA_SIG:
		return len >= ECDSA_SIG_MIN_LEN && len <= ECDSA_SIG_MAX_LEN;
	case LLEXT_AUTH_TLV_RSA2048_PSS:
		return len == RSA2048_SIG_LEN;
	case LLEXT_AUTH_TLV_RSA3072_PSS:
		return len == RSA3072_SIG_LEN;
	default:
		return false;
	}
}

enum llext_auth_outcome llext_auth_parse_unprot(const uint8_t *buf, size_t len,
						struct llext_auth_unprot *unprot)
{
	size_t off = LLEXT_AUTH_TLV_INFO_LEN;
	enum llext_auth_outcome ret;

	memset(unprot, 0, sizeof(*unprot));

	ret = check_area(buf, len, LLEXT_AUTH_TLV_INFO_MAGIC);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	while (off < len) {
		uint16_t type;
		uint16_t tlv_len;
		const uint8_t *val;
		bool ok;

		ret = tlv_next(buf, len, &off, &type, &tlv_len, &val);
		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}

		switch (type) {
		case LLEXT_AUTH_TLV_SHA256:
		case LLEXT_AUTH_TLV_SHA384:
			ok = unprot->hash == NULL &&
			     tlv_len == (type == LLEXT_AUTH_TLV_SHA256
						 ? PSA_HASH_LENGTH(PSA_ALG_SHA_256)
						 : PSA_HASH_LENGTH(PSA_ALG_SHA_384));
			unprot->hash = val;
			unprot->hash_type = type;
			unprot->hash_len = tlv_len;
			break;
		case LLEXT_AUTH_TLV_KEYHASH:
			ok = unprot->keyhash == NULL;
			unprot->keyhash = val;
			unprot->keyhash_len = tlv_len;
			break;
		case LLEXT_AUTH_TLV_ECDSA_SIG:
		case LLEXT_AUTH_TLV_RSA2048_PSS:
		case LLEXT_AUTH_TLV_RSA3072_PSS:
			ok = unprot->sig == NULL && sig_len_valid(type, tlv_len);
			unprot->sig = val;
			unprot->sig_type = type;
			unprot->sig_len = tlv_len;
			break;
		case LLEXT_AUTH_TLV_PUBKEY:
			ok = true;
			break;
		default:
			/* Includes SHA512, Ed25519 and SIG_PURE, which are not supported */
			ok = false;
			break;
		}

		if (!ok) {
			return LLEXT_AUTH_FORMAT;
		}
	}

	if (unprot->hash == NULL || unprot->keyhash == NULL || unprot->sig == NULL ||
	    unprot->keyhash_len != unprot->hash_len) {
		return LLEXT_AUTH_FORMAT;
	}

	return LLEXT_AUTH_ACCEPTED;
}

/* Parse one minimally encoded, non-negative DER INTEGER into raw[coord_len] */
static bool der_int(const uint8_t *der, size_t len, size_t *off, size_t coord_len, uint8_t *raw)
{
	const uint8_t *v;
	size_t n;

	if (len - *off < DER_HDR_LEN || der[*off] != DER_TAG_INTEGER) {
		return false;
	}

	n = der[*off + 1U];
	v = &der[*off + DER_HDR_LEN];
	if (n == 0U || n > coord_len + 1U || len - *off - DER_HDR_LEN < n) {
		return false;
	}

	/* Negative, or a leading zero not needed for the sign bit */
	if ((v[0] & DER_HIGH_BIT) != 0U ||
	    (n > 1U && v[0] == 0U && (v[1] & DER_HIGH_BIT) == 0U)) {
		return false;
	}

	if (v[0] == 0U && n > 1U) {
		v++;
		n--;
	}

	if (n > coord_len) {
		return false;
	}

	memset(raw, 0, coord_len - n);
	memcpy(&raw[coord_len - n], v, n);
	*off += DER_HDR_LEN + der[*off + 1U];

	return true;
}

enum llext_auth_outcome llext_auth_ecdsa_der_to_raw(const uint8_t *der, size_t der_len,
						    size_t coord_len, uint8_t *raw)
{
	size_t seq_end;
	size_t off = DER_HDR_LEN;

	if (der_len < DER_HDR_LEN || der[0] != DER_TAG_SEQUENCE || der[1] >= DER_HIGH_BIT ||
	    der_len - DER_HDR_LEN < der[1]) {
		return LLEXT_AUTH_FORMAT;
	}

	seq_end = DER_HDR_LEN + der[1];
	if (!der_int(der, seq_end, &off, coord_len, raw) ||
	    !der_int(der, seq_end, &off, coord_len, &raw[coord_len]) || off != seq_end) {
		return LLEXT_AUTH_FORMAT;
	}

	/* Only zero padding up to the TLV length may follow */
	for (size_t i = seq_end; i < der_len; i++) {
		if (der[i] != 0U) {
			return LLEXT_AUTH_FORMAT;
		}
	}

	return LLEXT_AUTH_ACCEPTED;
}
