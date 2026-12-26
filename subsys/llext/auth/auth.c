/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Authenticated llext_load() front end and the public auth API */

#include <errno.h>
#include <string.h>
#include <psa/crypto.h>
#include <zephyr/init.h>
#include <zephyr/llext/symbol.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/printk.h>

#include "auth_priv.h"
#include "../llext_priv.h"

LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

/* Used only under llext_lock */
struct llext_auth_ctx llext_auth_cur;

static enum llext_auth_outcome errno_outcome(int err)
{
	switch (err) {
	case -ENOMEM:
		return LLEXT_AUTH_NO_MEM;
	case -ENODATA:
	case -ENOENT:
	case -ENOSPC:
		return LLEXT_AUTH_LINK;
	default:
		return LLEXT_AUTH_FORMAT;
	}
}

/* Load and publish a new extension with the authentication record of ctx */
static enum llext_auth_outcome load_new(struct llext_loader *ldr, struct llext **ext,
					const struct llext_load_param *ldr_parm)
{
	struct llext_auth_ctx *ctx = &llext_auth_cur;
	int ret;

	*ext = llext_alloc_metadata(sizeof(struct llext));
	if (*ext == NULL) {
		return LLEXT_AUTH_NO_MEM;
	}

	ctx->linking = true;
	ret = do_llext_load(ldr, *ext, ldr_parm);
	ctx->linking = false;

	if (ret == 0) {
		(*ext)->auth = ctx->info;
		llext_publish(*ext, ctx->name);
		return LLEXT_AUTH_ACCEPTED;
	}

	llext_free_metadata(*ext);
	*ext = NULL;

	if (ctx->link_outcome != LLEXT_AUTH_ACCEPTED) {
		return ctx->link_outcome;
	}

	if (ctx->loader_outcome != LLEXT_AUTH_ACCEPTED) {
		return ctx->loader_outcome;
	}

	return errno_outcome(ret);
}

static enum llext_auth_outcome load_unsigned(struct llext_loader *ldr, struct llext **ext,
					     const struct llext_load_param *ldr_parm)
{
	enum llext_auth_outcome outcome;

	if (!IS_ENABLED(CONFIG_LLEXT_AUTH_PERMISSIVE)) {
		return LLEXT_AUTH_FORMAT;
	}

	for (size_t i = 0; i < llext_auth_pin_count; i++) {
		if (strcmp(llext_auth_pins[i].name, llext_auth_cur.name) == 0) {
			outcome = llext_auth_override(&llext_auth_cur, LLEXT_AUTH_NAME_DENIED);
			if (outcome != LLEXT_AUTH_ACCEPTED) {
				return outcome;
			}
			break;
		}
	}

	if (llext_by_name(llext_auth_cur.name) != NULL) {
		return LLEXT_AUTH_NAME_BOUND;
	}

	outcome = load_new(ldr, ext, ldr_parm);

	return outcome == LLEXT_AUTH_ACCEPTED ? LLEXT_AUTH_UNSIGNED : outcome;
}

static enum llext_auth_outcome load_signed(struct llext_loader *ldr, struct llext **ext,
					   const struct llext_load_param *ldr_parm)
{
	struct llext_auth_ctx *ctx = &llext_auth_cur;
	struct llext *existing;
	enum llext_auth_outcome outcome;

	outcome = llext_auth_authorize(ctx, &existing);
	if (outcome != LLEXT_AUTH_ACCEPTED) {
		return outcome;
	}

	if (existing != NULL) {
		existing->use_count++;
		*ext = existing;
		return LLEXT_AUTH_ACCEPTED;
	}

	outcome = load_new(llext_auth_loader_pass2(ldr, &ctx->hdr), ext, ldr_parm);
	if (outcome != LLEXT_AUTH_ACCEPTED) {
		return outcome;
	}

	llext_auth_loader_export(ldr);

	return ctx->info.trust == LLEXT_AUTH_VERIFIED ? LLEXT_AUTH_ACCEPTED
						       : LLEXT_AUTH_PERMISSIVE_ACCEPT;
}

int llext_auth_load(struct llext_loader *ldr, const char *name, struct llext **ext,
		    const struct llext_load_param *ldr_parm)
{
	struct llext_auth_ctx *ctx = &llext_auth_cur;
	enum llext_auth_outcome outcome;
	const uint8_t *keyhash = NULL;
	int ret = 0;

	*ext = NULL;
	memset(ctx, 0, sizeof(*ctx));
	ctx->name = name;

	if (strnlen(name, (size_t)LLEXT_MAX_NAME_LEN + 1U) > (size_t)LLEXT_MAX_NAME_LEN) {
		/* llext_publish() would truncate it to a name that was not checked */
		outcome = LLEXT_AUTH_NAME_DENIED;
		goto out;
	}

	if (ldr_parm != NULL && (!ldr_parm->relocate_local || ldr_parm->pre_located ||
				 ldr_parm->section_detached != NULL)) {
		/* No relocation means no link checks, in-place loads bypass the checking loader */
		outcome = LLEXT_AUTH_FORMAT;
		ret = -ENOTSUP;
		goto out;
	}

	if (psa_crypto_init() != PSA_SUCCESS) {
		outcome = LLEXT_AUTH_CRYPTO;
		goto out;
	}

	if (llext_prepare(ldr) != 0) {
		outcome = LLEXT_AUTH_IO;
		goto out;
	}

	outcome = llext_auth_authenticate(ldr, ctx);
	if (outcome == LLEXT_AUTH_UNSIGNED) {
		/* do_llext_load() prepares the loader again */
		llext_finalize(ldr);
		outcome = load_unsigned(ldr, ext, ldr_parm);
		goto out;
	}

	if (outcome == LLEXT_AUTH_ACCEPTED) {
		outcome = load_signed(ldr, ext, ldr_parm);
		if (outcome == LLEXT_AUTH_ACCEPTED && (*ext)->use_count > 1U) {
			ret = (int)((*ext)->use_count - 1U);
		}
	}

	llext_finalize(ldr);

out:
	if (outcome == LLEXT_AUTH_NO_ANCHOR ||
	    (outcome == LLEXT_AUTH_PERMISSIVE_ACCEPT && ctx->overridden == LLEXT_AUTH_NO_ANCHOR)) {
		keyhash = ctx->keyhash;
	}

	llext_auth_emit(outcome, outcome == LLEXT_AUTH_PERMISSIVE_ACCEPT ? ctx->overridden
									 : LLEXT_AUTH_ACCEPTED,
			ctx->verified, name, ctx->info.digest_len != 0U ? &ctx->info : NULL,
			keyhash);

	return ret != 0 ? ret : llext_auth_errno(outcome);
}

void llext_auth_link_fail(enum llext_auth_outcome outcome)
{
	if (llext_auth_cur.link_outcome == LLEXT_AUTH_ACCEPTED) {
		llext_auth_cur.link_outcome = outcome;
	}
}

int llext_auth_check_builtin(const char *name, const void *addr)
{
	const struct llext_auth_anchor *a = llext_auth_cur.anchor;
	const char *group = NULL;

	if (!llext_auth_cur.linking || a == NULL) {
		/* Unsigned, or the anchor check was overridden */
		return 0;
	}

	/* Aliases share an address, so any of their groups may allow it */
	TYPE_SECTION_FOREACH(const struct llext_export_group_tag, llext_export_group_tag, tag) {
		if (tag->addr != addr) {
			continue;
		}

		group = tag->group;
		for (size_t i = 0; i < a->import_groups_cnt; i++) {
			if (strcmp(a->import_groups[i], group) == 0) {
				return 0;
			}
		}
	}

	LOG_ERR("%s: symbol %s (group %s) not in the Import Groups of anchor %s",
		llext_auth_cur.name, name, group != NULL ? group : "?", a->name);

	if (llext_auth_override(&llext_auth_cur, LLEXT_AUTH_IMPORT_DENIED) ==
	    LLEXT_AUTH_ACCEPTED) {
		return 0;
	}

	llext_auth_link_fail(LLEXT_AUTH_IMPORT_DENIED);

	return -EACCES;
}

bool llext_auth_strict(void)
{
	return llext_auth_cur.linking && llext_auth_cur.info.trust == LLEXT_AUTH_VERIFIED;
}

int llext_auth_check_abs(const char *name)
{
	if (!llext_auth_strict()) {
		return 0;
	}

	/* An absolute address can reach any built-in, whatever its group */
	LOG_ERR("%s: relocation against absolute symbol %s", llext_auth_cur.name, name);

	if (llext_auth_override(&llext_auth_cur, LLEXT_AUTH_IMPORT_DENIED) ==
	    LLEXT_AUTH_ACCEPTED) {
		return 0;
	}

	llext_auth_link_fail(LLEXT_AUTH_IMPORT_DENIED);

	return -EACCES;
}

bool llext_auth_provider_eligible(const struct llext *provider)
{
	const struct llext_auth_anchor *a = llext_auth_cur.anchor;

	return provider->auth.trust == LLEXT_AUTH_VERIFIED &&
	       llext_auth_vid_in(provider->auth.id.vid, a->providers, a->providers_cnt);
}

struct by_identity {
	const struct llext_auth_identity *id;
	struct llext *ext;
};

static int by_identity_iterate(struct llext *ext, void *arg)
{
	struct by_identity *b = arg;

	if (ext->auth.trust == LLEXT_AUTH_VERIFIED && llext_auth_same_id(&ext->auth.id, b->id)) {
		b->ext = ext;
		return 1;
	}

	return 0;
}

struct llext *llext_by_identity(const struct llext_auth_identity *id)
{
	struct by_identity b = {.id = id};

	llext_iterate(by_identity_iterate, &b);

	return b.ext;
}

int llext_auth_info_get(const struct llext *ext, struct llext_auth_info *info)
{
	if (ext->auth.digest_len == 0U) {
		return -ENODATA;
	}

	*info = ext->auth;

	return 0;
}

const char *llext_auth_anchor_name(uint8_t anchor)
{
	if (anchor >= llext_auth_anchor_count) {
		return NULL;
	}

	return llext_auth_anchors[anchor].name;
}

int llext_auth_floor_of(const struct llext_auth_identity *id, uint32_t *lowest)
{
	bool covered = false;
	bool ratchet = false;

	*lowest = 0U;

	for (size_t i = 0; i < llext_auth_anchor_count; i++) {
		const struct llext_auth_anchor *a = &llext_auth_anchors[i];

		if (llext_auth_vid_in(id->vid, a->ns, a->ns_cnt)) {
			covered = true;
			*lowest = MAX(*lowest, a->min_counter);
			ratchet = ratchet || a->ratchet_commit;
		}
	}

	if (!covered) {
		return -ENOENT;
	}

	if (IS_ENABLED(CONFIG_LLEXT_AUTH_FLOOR) && ratchet) {
		uint32_t committed;
		int ret = llext_auth_floor_committed(id, &committed);

		if (ret != 0) {
			return ret;
		}

		*lowest = MAX(*lowest, committed);
	}

	return 0;
}

int llext_auth_floor_get(const struct llext_auth_identity *id, uint32_t *counter)
{
	int ret;

	k_mutex_lock(&llext_lock, K_FOREVER);
	ret = llext_auth_floor_of(id, counter);
	k_mutex_unlock(&llext_lock);

	return ret;
}

int llext_auth_commit(const struct llext *ext)
{
	const struct llext_auth_anchor *a;
	int ret;

	k_mutex_lock(&llext_lock, K_FOREVER);

	if (ext->auth.trust != LLEXT_AUTH_VERIFIED) {
		ret = -EPERM;
		goto out;
	}

	__ASSERT_NO_MSG(ext->auth.anchor < llext_auth_anchor_count);
	a = &llext_auth_anchors[ext->auth.anchor];
	if (!IS_ENABLED(CONFIG_LLEXT_AUTH_FLOOR) || !a->ratchet_commit) {
		ret = -ENOTSUP;
		goto out;
	}

	ret = llext_auth_floor_commit(&ext->auth.id, ext->auth.counter);
	llext_auth_emit(ret == 0 ? LLEXT_AUTH_COMMITTED : LLEXT_AUTH_STORAGE, LLEXT_AUTH_ACCEPTED,
			true, ext->name, &ext->auth, NULL);

out:
	k_mutex_unlock(&llext_lock);

	return ret;
}

#ifdef CONFIG_LLEXT_AUTH_PERMISSIVE
static int permissive_banner(void)
{
	printk("*** LLEXT authentication: PERMISSIVE MODE, not for production ***\n");

	return 0;
}

SYS_INIT(permissive_banner, APPLICATION, 0);
#endif
