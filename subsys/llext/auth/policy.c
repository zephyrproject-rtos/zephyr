/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Authentication (signature) and authorization (policy) of an image */

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <psa/crypto.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "auth_priv.h"

LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

BUILD_ASSERT(IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P256) ||
	     IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P384) ||
	     IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_RSA2048) ||
	     IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_RSA3072),
	     "At least one LLEXT_AUTH_ALG_* option must be enabled");

#define ECDSA_COORD_MAX_LEN                                                                        \
	PSA_BITS_TO_BYTES(IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P384) ? 384U : 256U)

struct alg_desc {
	psa_algorithm_t psa_alg;
	uint16_t hash_tlv;
	uint16_t sig_tlv;
	/* ECDSA coordinate length, 0 for RSA */
	uint8_t coord_len;
	bool enabled;
};

static const struct alg_desc algs[] = {
	[LLEXT_AUTH_ALG_ECDSA_P256] = {PSA_ALG_ECDSA(PSA_ALG_SHA_256), LLEXT_AUTH_TLV_SHA256,
				       LLEXT_AUTH_TLV_ECDSA_SIG, PSA_BITS_TO_BYTES(256U),
				       IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P256)},
	[LLEXT_AUTH_ALG_ECDSA_P384] = {PSA_ALG_ECDSA(PSA_ALG_SHA_384), LLEXT_AUTH_TLV_SHA384,
				       LLEXT_AUTH_TLV_ECDSA_SIG, PSA_BITS_TO_BYTES(384U),
				       IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P384)},
	[LLEXT_AUTH_ALG_RSA2048_PSS] = {PSA_ALG_RSA_PSS(PSA_ALG_SHA_256), LLEXT_AUTH_TLV_SHA256,
					LLEXT_AUTH_TLV_RSA2048_PSS, 0U,
					IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_RSA2048)},
	[LLEXT_AUTH_ALG_RSA3072_PSS] = {PSA_ALG_RSA_PSS(PSA_ALG_SHA_256), LLEXT_AUTH_TLV_SHA256,
					LLEXT_AUTH_TLV_RSA3072_PSS, 0U,
					IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_RSA3072)},
};

BUILD_ASSERT(ARRAY_SIZE(algs) == (size_t)LLEXT_AUTH_ALG_RSA3072_PSS + 1U);

enum llext_auth_outcome llext_auth_override(struct llext_auth_ctx *ctx,
					    enum llext_auth_outcome outcome)
{
	if (!IS_ENABLED(CONFIG_LLEXT_AUTH_PERMISSIVE)) {
		return outcome;
	}

	if (ctx->overridden == LLEXT_AUTH_ACCEPTED) {
		ctx->overridden = outcome;
	}

	ctx->info.trust = LLEXT_AUTH_UNVERIFIED;
	LOG_WRN("%s: %s overridden (permissive mode)", ctx->name, llext_auth_outcome_str(outcome));

	return LLEXT_AUTH_ACCEPTED;
}

bool llext_auth_vid_in(const uint8_t vid[UUID_SIZE], const uint8_t list[][UUID_SIZE], size_t cnt)
{
	for (size_t i = 0; i < cnt; i++) {
		if (memcmp(vid, list[i], UUID_SIZE) == 0) {
			return true;
		}
	}

	return false;
}

static enum llext_auth_outcome import_key(size_t idx, psa_key_id_t *key)
{
	const struct llext_auth_anchor *a = &llext_auth_anchors[idx];
	const struct alg_desc *alg = &algs[a->alg];
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;

	if (llext_auth_anchor_keys[idx] != PSA_KEY_ID_NULL) {
		*key = llext_auth_anchor_keys[idx];
		return LLEXT_AUTH_ACCEPTED;
	}

	psa_set_key_type(&attr, alg->coord_len != 0U
					? PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1)
					: PSA_KEY_TYPE_RSA_PUBLIC_KEY);
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
	psa_set_key_algorithm(&attr, alg->psa_alg);

	if (psa_import_key(&attr, a->key, a->key_len, key) != PSA_SUCCESS) {
		LOG_ERR("Cannot import key of anchor %s", a->name);
		return LLEXT_AUTH_CRYPTO;
	}

	llext_auth_anchor_keys[idx] = *key;

	return LLEXT_AUTH_ACCEPTED;
}

/* A persistent key must still be the key the Policy File was built with */
static enum llext_auth_outcome check_persistent_key(const struct llext_auth_anchor *a)
{
	uint8_t pub[PSA_EXPORT_PUBLIC_KEY_MAX_SIZE];
	size_t len;

	if (psa_export_public_key(a->psa_key_id, pub, sizeof(pub), &len) != PSA_SUCCESS ||
	    len != a->key_len || !llext_auth_ct_equal(pub, a->key, len)) {
		LOG_ERR("Key %#x of anchor %s is missing or replaced", a->psa_key_id, a->name);
		return LLEXT_AUTH_CRYPTO;
	}

	return LLEXT_AUTH_ACCEPTED;
}

static enum llext_auth_outcome verify_sig(struct llext_auth_ctx *ctx, const uint8_t *digest,
					  size_t digest_len)
{
	const struct llext_auth_anchor *a = ctx->anchor;
	const struct alg_desc *alg = &algs[a->alg];
	/* Anchors of a disabled algorithm fail with ALG_MISMATCH before this */
	uint8_t raw[2U * ECDSA_COORD_MAX_LEN];
	const uint8_t *sig = ctx->unprot.sig;
	size_t sig_len = ctx->unprot.sig_len;
	psa_key_id_t key;
	enum llext_auth_outcome ret;
	psa_status_t status;

	if (alg->coord_len != 0U) {
		ret = llext_auth_ecdsa_der_to_raw(sig, sig_len, alg->coord_len, raw);
		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}

		sig = raw;
		sig_len = 2U * alg->coord_len;
	}

	if (a->psa_key_id != 0U) {
		ret = check_persistent_key(a);
		key = a->psa_key_id;
	} else {
		ret = import_key(ctx->info.anchor, &key);
	}

	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	status = psa_verify_hash(key, alg->psa_alg, digest, digest_len, sig, sig_len);
	if (status == PSA_ERROR_INVALID_SIGNATURE) {
		return LLEXT_AUTH_BAD_SIG;
	}

	return status == PSA_SUCCESS ? LLEXT_AUTH_ACCEPTED : LLEXT_AUTH_CRYPTO;
}

static const struct llext_auth_anchor *select_anchor(const struct llext_auth_unprot *u)
{
	const struct llext_auth_anchor *found = NULL;

	/* The generator rejects duplicate KEYHASHes, so at most one anchor matches */
	for (size_t i = 0; i < llext_auth_anchor_count; i++) {
		const struct llext_auth_anchor *a = &llext_auth_anchors[i];

		if (algs[a->alg].hash_tlv == u->hash_type &&
		    llext_auth_ct_equal(a->keyhash, u->keyhash, u->keyhash_len)) {
			found = a;
		}
	}

	return found;
}

static enum llext_auth_outcome read_unprot(struct llext_loader *ldr, struct llext_auth_ctx *ctx)
{
	static uint8_t unprot_buf[CONFIG_LLEXT_AUTH_MAX_TLV_SIZE];
	size_t pos = (size_t)ctx->hdr.hdr_size + ctx->hdr.img_size + ctx->hdr.prot_size;
	uint32_t tot;
	enum llext_auth_outcome ret;

	ret = llext_auth_read_at(ldr, pos, unprot_buf, LLEXT_AUTH_TLV_INFO_LEN);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	ret = llext_auth_parse_tlv_info(unprot_buf, LLEXT_AUTH_TLV_INFO_MAGIC, &tot);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	pos += LLEXT_AUTH_TLV_INFO_LEN;
	ret = llext_auth_read_at(ldr, pos, &unprot_buf[LLEXT_AUTH_TLV_INFO_LEN],
				 tot - LLEXT_AUTH_TLV_INFO_LEN);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	return llext_auth_parse_unprot(unprot_buf, tot, &ctx->unprot);
}

enum llext_auth_outcome llext_auth_authenticate(struct llext_loader *ldr,
						struct llext_auth_ctx *ctx)
{
	static uint8_t raw_hdr[LLEXT_AUTH_HDR_LEN];
	struct llext_auth_pass1 p1 = {.hdr = &ctx->hdr};
	const struct llext_auth_unprot *u = &ctx->unprot;
	enum llext_auth_outcome ret;

	ctx->info.anchor = LLEXT_AUTH_ANCHOR_NONE;

	/* Size limits are checked before anything is hashed */
	ret = llext_auth_read_at(ldr, 0, raw_hdr, sizeof(raw_hdr));
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	ret = llext_auth_parse_hdr(raw_hdr, &ctx->hdr);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	/* The unprotected area names the hash algorithm of pass 1 */
	ret = read_unprot(ldr, ctx);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	if (u->hash_type == LLEXT_AUTH_TLV_SHA256) {
		p1.hash_alg = PSA_ALG_SHA_256;
	} else if (u->hash_type == LLEXT_AUTH_TLV_SHA384 &&
		   IS_ENABLED(CONFIG_LLEXT_AUTH_ALG_ECDSA_P384)) {
		p1.hash_alg = PSA_ALG_SHA_384;
	} else {
		/* No anchor can use this hash, and it cannot be computed */
		return LLEXT_AUTH_ALG_MISMATCH;
	}

	ret = llext_auth_loader_pass1(ldr, raw_hdr, &p1);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	ret = llext_auth_parse_prot(p1.prot, ctx->hdr.prot_size, &ctx->info, &ctx->has_abi,
				    &ctx->reserved);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	/* A non-zero digest_len marks the record as parsed */
	ctx->info.digest_len = p1.digest_len;
	memcpy(ctx->info.digest, p1.digest, p1.digest_len);

	ctx->keyhash = u->keyhash;
	ctx->anchor = select_anchor(u);
	if (ctx->anchor == NULL) {
		ret = llext_auth_override(ctx, LLEXT_AUTH_NO_ANCHOR);
	} else if (!algs[ctx->anchor->alg].enabled ||
		   u->sig_type != algs[ctx->anchor->alg].sig_tlv) {
		ctx->anchor = NULL;
		ret = llext_auth_override(ctx, LLEXT_AUTH_ALG_MISMATCH);
	} else {
		ptrdiff_t idx = ctx->anchor - llext_auth_anchors;

		ctx->info.anchor = (uint8_t)idx;
	}

	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	if (!llext_auth_ct_equal(p1.digest, u->hash, u->hash_len) || p1.digest_len != u->hash_len) {
		return LLEXT_AUTH_BAD_HASH;
	}

	/* No anchor here means NO_ANCHOR or ALG_MISMATCH was overridden */
	if (ctx->anchor == NULL) {
		return LLEXT_AUTH_ACCEPTED;
	}

	ret = verify_sig(ctx, p1.digest, p1.digest_len);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	ctx->verified = true;
	if (ctx->overridden == LLEXT_AUTH_ACCEPTED) {
		ctx->info.trust = LLEXT_AUTH_VERIFIED;
	}

	return LLEXT_AUTH_ACCEPTED;
}

static enum llext_auth_outcome check_floor(struct llext_auth_ctx *ctx)
{
	uint32_t lowest;
	int ret = llext_auth_floor_of(&ctx->info.id, &lowest);

	if (ret != 0 && ret != -ENOENT) {
		return LLEXT_AUTH_STORAGE;
	}

	if (ctx->info.counter < MAX(lowest, ctx->anchor->min_counter)) {
		return llext_auth_override(ctx, LLEXT_AUTH_BELOW_FLOOR);
	}

	return LLEXT_AUTH_ACCEPTED;
}

static enum llext_auth_outcome check_abi(struct llext_auth_ctx *ctx)
{
	const struct llext_auth_info *info = &ctx->info;
	bool required = ctx->anchor == NULL || ctx->anchor->abi_required;

	if (!ctx->has_abi) {
		return required ? llext_auth_override(ctx, LLEXT_AUTH_ABI) : LLEXT_AUTH_ACCEPTED;
	}

	if (info->abi_major != CONFIG_LLEXT_ABI_VERSION_MAJOR ||
	    info->abi_minor > CONFIG_LLEXT_ABI_VERSION_MINOR) {
		return llext_auth_override(ctx, LLEXT_AUTH_ABI);
	}

	return LLEXT_AUTH_ACCEPTED;
}

static const struct llext_auth_pin *find_pin(const char *name)
{
	for (size_t i = 0; i < llext_auth_pin_count; i++) {
		if (strcmp(llext_auth_pins[i].name, name) == 0) {
			return &llext_auth_pins[i];
		}
	}

	return NULL;
}

static enum llext_auth_outcome check_name(struct llext_auth_ctx *ctx, struct llext **existing)
{
	const struct llext_auth_pin *pin = find_pin(ctx->name);
	struct llext *loaded = llext_by_name(ctx->name);

	/* A pinned name binds only the pinned identity */
	if (pin != NULL && !llext_auth_same_id(&pin->id, &ctx->info.id)) {
		enum llext_auth_outcome ret = llext_auth_override(ctx, LLEXT_AUTH_NAME_DENIED);

		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}
	}

	/* A loaded name is shared only with the same image */
	if (loaded != NULL) {
		if (loaded->auth.trust == LLEXT_AUTH_VERIFIED &&
		    ctx->info.trust == LLEXT_AUTH_VERIFIED &&
		    llext_auth_same_id(&loaded->auth.id, &ctx->info.id) &&
		    loaded->auth.digest_len == ctx->info.digest_len &&
		    memcmp(loaded->auth.digest, ctx->info.digest, ctx->info.digest_len) == 0) {
			*existing = loaded;
			return LLEXT_AUTH_ACCEPTED;
		}

		return LLEXT_AUTH_NAME_BOUND;
	}

	/* One verified instance per identity, unverified claims do not count */
	if (ctx->info.trust == LLEXT_AUTH_VERIFIED) {
		const struct llext *holder = llext_by_identity(&ctx->info.id);

		if (holder != NULL) {
			return LLEXT_AUTH_IDENTITY_LOADED;
		}
	}

	if (pin == NULL && ctx->anchor != NULL && !ctx->anchor->claim_unpinned) {
		return llext_auth_override(ctx, LLEXT_AUTH_NAME_DENIED);
	}

	return LLEXT_AUTH_ACCEPTED;
}

enum llext_auth_outcome llext_auth_authorize(struct llext_auth_ctx *ctx, struct llext **existing)
{
	enum llext_auth_outcome ret;

	*existing = NULL;

	if (ctx->reserved) {
		ret = llext_auth_override(ctx, LLEXT_AUTH_RESERVED_FIELD);
		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}
	}

	/* No anchor here means NO_ANCHOR or ALG_MISMATCH was overridden */
	if (ctx->anchor != NULL) {
		if (!llext_auth_vid_in(ctx->info.id.vid, ctx->anchor->ns, ctx->anchor->ns_cnt)) {
			ret = llext_auth_override(ctx, LLEXT_AUTH_NAMESPACE);
			if (ret != LLEXT_AUTH_ACCEPTED) {
				return ret;
			}
		}

		ret = check_floor(ctx);
		if (ret != LLEXT_AUTH_ACCEPTED) {
			return ret;
		}
	}

	ret = check_abi(ctx);
	if (ret != LLEXT_AUTH_ACCEPTED) {
		return ret;
	}

	return check_name(ctx, existing);
}
