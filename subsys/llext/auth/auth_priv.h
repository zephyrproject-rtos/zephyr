/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_LLEXT_AUTH_PRIV_H_
#define ZEPHYR_SUBSYS_LLEXT_AUTH_PRIV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <psa/crypto.h>
#include <zephyr/llext/auth.h>
#include <zephyr/llext/llext.h>
#include <zephyr/llext/loader.h>

#define LLEXT_AUTH_ANCHOR_NONE UINT8_MAX

/* MCUboot image format */
#define LLEXT_AUTH_IMAGE_MAGIC     0x96f3b83dU
#define LLEXT_AUTH_HDR_LEN         32U
#define LLEXT_AUTH_HDR_SIZE_OFF    8U
#define LLEXT_AUTH_PROT_SIZE_OFF   10U
#define LLEXT_AUTH_IMG_SIZE_OFF    12U
#define LLEXT_AUTH_FLAGS_OFF       16U
#define LLEXT_AUTH_TLV_INFO_LEN    4U
/* A TLV entry is type, length, value */
#define LLEXT_AUTH_TLV_HDR_LEN     4U
#define LLEXT_AUTH_TLV_LEN_OFF     2U
#define LLEXT_AUTH_TLV_PROT_MAGIC  0x6908U
#define LLEXT_AUTH_TLV_INFO_MAGIC  0x6907U
#define LLEXT_AUTH_F_NON_BOOTABLE  0x10U

#define LLEXT_AUTH_TLV_KEYHASH     0x01U
#define LLEXT_AUTH_TLV_PUBKEY      0x02U
#define LLEXT_AUTH_TLV_SHA256      0x10U
#define LLEXT_AUTH_TLV_SHA384      0x11U
#define LLEXT_AUTH_TLV_RSA2048_PSS 0x20U
#define LLEXT_AUTH_TLV_ECDSA_SIG   0x22U
#define LLEXT_AUTH_TLV_RSA3072_PSS 0x23U
#define LLEXT_AUTH_TLV_SEC_CNT     0x50U
#define LLEXT_AUTH_TLV_UUID_VID    0x74U
#define LLEXT_AUTH_TLV_UUID_CID    0x75U

#define LLEXT_AUTH_MAX_DIGEST_LEN                                                                  \
	(IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P384) ? PSA_HASH_LENGTH(PSA_ALG_SHA_384)           \
						  : PSA_HASH_LENGTH(PSA_ALG_SHA_256))

enum llext_auth_alg {
	LLEXT_AUTH_ALG_ECDSA_P256,
	LLEXT_AUTH_ALG_ECDSA_P384,
	LLEXT_AUTH_ALG_RSA2048_PSS,
	LLEXT_AUTH_ALG_RSA3072_PSS,
};

/* Generated from the Policy File */
struct llext_auth_anchor {
	const char *name;
	const uint8_t *key;
	const uint8_t (*ns)[UUID_SIZE];
	const uint8_t (*providers)[UUID_SIZE];
	const char *const *import_groups;
	uint32_t psa_key_id;
	uint32_t min_counter;
	uint16_t key_len;
	uint8_t keyhash[LLEXT_AUTH_MAX_DIGEST_LEN];
	uint8_t alg;
	uint8_t ns_cnt;
	uint8_t providers_cnt;
	uint8_t import_groups_cnt;
	bool ratchet_commit;
	bool claim_unpinned;
	bool abi_required;
};

struct llext_auth_pin {
	const char *name;
	struct llext_auth_identity id;
};

extern const struct llext_auth_anchor llext_auth_anchors[];
extern const size_t llext_auth_anchor_count;
extern const struct llext_auth_pin llext_auth_pins[];
extern const size_t llext_auth_pin_count;
/* PSA ids of the imported static anchor keys, 0 until first use */
extern uint32_t llext_auth_anchor_keys[];

/* image.c */
struct llext_auth_hdr {
	uint32_t hdr_size;
	uint32_t img_size;
	uint32_t prot_size;
	uint32_t flags;
};

struct llext_auth_unprot {
	const uint8_t *hash;
	const uint8_t *keyhash;
	const uint8_t *sig;
	uint16_t hash_type;
	uint16_t hash_len;
	uint16_t keyhash_len;
	uint16_t sig_type;
	uint16_t sig_len;
};

enum llext_auth_outcome llext_auth_parse_hdr(const uint8_t raw[LLEXT_AUTH_HDR_LEN],
					     struct llext_auth_hdr *hdr);
enum llext_auth_outcome llext_auth_parse_tlv_info(const uint8_t raw[LLEXT_AUTH_TLV_INFO_LEN],
						  uint16_t magic, uint32_t *tot);
enum llext_auth_outcome llext_auth_parse_prot(const uint8_t *buf, size_t len,
					      struct llext_auth_info *info, bool *has_abi,
					      bool *reserved);
enum llext_auth_outcome llext_auth_parse_unprot(const uint8_t *buf, size_t len,
						struct llext_auth_unprot *unprot);
enum llext_auth_outcome llext_auth_ecdsa_der_to_raw(const uint8_t *der, size_t der_len,
						    size_t coord_len, uint8_t *raw);
bool llext_auth_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);

static inline bool llext_auth_same_id(const struct llext_auth_identity *a,
				      const struct llext_auth_identity *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

/* loader.c */
struct llext_auth_pass1 {
	const struct llext_auth_hdr *hdr;
	uint32_t hash_alg;
	const uint8_t *prot;
	uint8_t digest[LLEXT_AUTH_MAX_DIGEST_LEN];
	size_t digest_len;
};

enum llext_auth_outcome llext_auth_read_at(struct llext_loader *ldr, size_t pos, void *buf,
					   size_t len);
enum llext_auth_outcome llext_auth_loader_pass1(struct llext_loader *inner,
						const uint8_t raw_hdr[LLEXT_AUTH_HDR_LEN],
						struct llext_auth_pass1 *p1);
struct llext_loader *llext_auth_loader_pass2(struct llext_loader *inner,
					     const struct llext_auth_hdr *hdr);
void llext_auth_loader_export(struct llext_loader *dst);

/* policy.c */
struct llext_auth_ctx {
	struct llext_auth_info info;
	struct llext_auth_hdr hdr;
	struct llext_auth_unprot unprot;
	const struct llext_auth_anchor *anchor;
	const char *name;
	const uint8_t *keyhash;
	enum llext_auth_outcome overridden;
	enum llext_auth_outcome link_outcome;
	enum llext_auth_outcome loader_outcome;
	bool has_abi;
	bool reserved;
	bool verified;
	bool linking;
};

extern struct llext_auth_ctx llext_auth_cur;

enum llext_auth_outcome llext_auth_override(struct llext_auth_ctx *ctx,
					    enum llext_auth_outcome outcome);
enum llext_auth_outcome llext_auth_authenticate(struct llext_loader *ldr,
						struct llext_auth_ctx *ctx);
enum llext_auth_outcome llext_auth_authorize(struct llext_auth_ctx *ctx, struct llext **existing);
bool llext_auth_vid_in(const uint8_t vid[UUID_SIZE], const uint8_t list[][UUID_SIZE], size_t cnt);
int llext_auth_floor_of(const struct llext_auth_identity *id, uint32_t *lowest);

/* floor.c, layout of the PSA ITS entry of a slot */
#define LLEXT_AUTH_SLOT_MAGIC   0x4C460001U
#define LLEXT_AUTH_SLOT_VID_OFF sizeof(uint32_t)
#define LLEXT_AUTH_SLOT_CID_OFF (LLEXT_AUTH_SLOT_VID_OFF + UUID_SIZE)
#define LLEXT_AUTH_SLOT_CNT_OFF (LLEXT_AUTH_SLOT_CID_OFF + UUID_SIZE)
#define LLEXT_AUTH_SLOT_LEN     (LLEXT_AUTH_SLOT_CNT_OFF + sizeof(uint32_t))

int llext_auth_floor_committed(const struct llext_auth_identity *id, uint32_t *counter);
int llext_auth_floor_commit(const struct llext_auth_identity *id, uint32_t counter);
int llext_auth_floor_slot_get(unsigned int slot, struct llext_auth_identity *id,
			      uint32_t *counter);

/* event.c */
void llext_auth_emit(enum llext_auth_outcome outcome, enum llext_auth_outcome overridden,
		     bool verified, const char *name, const struct llext_auth_info *info,
		     const uint8_t *keyhash);
int llext_auth_errno(enum llext_auth_outcome outcome);

#endif /* ZEPHYR_SUBSYS_LLEXT_AUTH_PRIV_H_ */
