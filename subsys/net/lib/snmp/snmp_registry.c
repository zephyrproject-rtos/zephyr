/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <string.h>

#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>

#include "snmp_registry.h"
#include "snmp_vacm.h"

int snmp_oid_cmp(const uint32_t *a, size_t a_len, const uint32_t *b, size_t b_len)
{
	size_t n = MIN(a_len, b_len);

	for (size_t i = 0U; i < n; i++) {
		if (a[i] != b[i]) {
			return (a[i] < b[i]) ? -1 : 1;
		}
	}

	if (a_len == b_len) {
		return 0;
	}

	return (a_len < b_len) ? -1 : 1;
}

bool snmp_oid_has_prefix(const uint32_t *oid, size_t oid_len, const uint32_t *prefix,
			 size_t prefix_len)
{
	if (oid_len < prefix_len) {
		return false;
	}

	for (size_t i = 0U; i < prefix_len; i++) {
		if (oid[i] != prefix[i]) {
			return false;
		}
	}

	return true;
}

enum snmp_lookup_result snmp_registry_lookup(const uint32_t *name, size_t name_len,
					     const struct snmp_object **obj, void **row)
{
	bool object_exists = false;

	*obj = NULL;

	STRUCT_SECTION_FOREACH(snmp_object, candidate) {
		const uint32_t *suffix;
		size_t suffix_len;

		if (!snmp_oid_has_prefix(name, name_len, candidate->oid, candidate->oid_len)) {
			continue;
		}

		object_exists = true;
		*obj = candidate;
		suffix = &name[candidate->oid_len];
		suffix_len = name_len - candidate->oid_len;

		if (candidate->table == NULL) {
			if (suffix_len == 1U && suffix[0] == 0U) {
				*row = NULL;
				return SNMP_LOOKUP_FOUND;
			}

			continue;
		}

		if (suffix_len == 0U) {
			continue;
		}

		*row = candidate->table->row_lookup(candidate->table, suffix, suffix_len);
		if (*row != NULL) {
			return SNMP_LOOKUP_FOUND;
		}
	}

	return object_exists ? SNMP_LOOKUP_NO_SUCH_INSTANCE : SNMP_LOOKUP_NO_SUCH_OBJECT;
}

const struct snmp_object *snmp_registry_object(const uint32_t *name, size_t name_len)
{
	const struct snmp_object *obj = NULL;

	/* The last one, as snmp_registry_lookup() gives for a name without an instance. */
	STRUCT_SECTION_FOREACH(snmp_object, candidate) {
		if (snmp_oid_has_prefix(name, name_len, candidate->oid, candidate->oid_len)) {
			obj = candidate;
		}
	}

	return obj;
}

/*
 * Instance that the search for the next one is looking at. Requests are
 * processed one at a time, so it is static rather than on the stack of the
 * agent's thread, which then does not grow with CONFIG_SNMP_OID_MAX_LEN.
 */
static uint32_t cand[CONFIG_SNMP_OID_MAX_LEN];

/* State of the search for the smallest instance greater than a target. */
struct next_ctx {
	const uint32_t *target;
	size_t target_len;
	/* Object whose instances are looked at. */
	const struct snmp_object *obj;
	/* Smallest instance found, of the object best, which is NULL without one. */
	const struct snmp_object *best;
	uint32_t *inst;
	size_t inst_len;
	void *row;
	/* View that the instances of obj must be in, NULL for none */
	const struct snmp_view *view;
};

/* Take the instance in cand when it is the smallest one after the target so far. */
static void next_offer(struct next_ctx *ctx, size_t cand_len, void *row)
{
	if (snmp_oid_cmp(cand, cand_len, ctx->target, ctx->target_len) <= 0) {
		return;
	}

	if (ctx->best != NULL && snmp_oid_cmp(cand, cand_len, ctx->inst, ctx->inst_len) >= 0) {
		return;
	}

	if (!snmp_view_contains(ctx->view, cand, cand_len)) {
		return;
	}

	memcpy(ctx->inst, cand, cand_len * sizeof(uint32_t));
	ctx->inst_len = cand_len;
	ctx->row = row;
	ctx->best = ctx->obj;
}

static void next_row_cb(void *row, void *user_data)
{
	struct next_ctx *ctx = user_data;
	const struct snmp_object *obj = ctx->obj;
	size_t max_arcs = CONFIG_SNMP_OID_MAX_LEN - obj->oid_len;
	int len;

	/* A row without an index, or with one that does not fit, is skipped. */
	len = obj->table->row_index(obj->table, row, &cand[obj->oid_len], max_arcs);
	if (len <= 0 || (size_t)len > max_arcs) {
		return;
	}

	next_offer(ctx, obj->oid_len + (size_t)len, row);
}

/* How many instances of an object the filter leaves in. */
static enum snmp_view_coverage filtered(const struct snmp_registry_filter *filter,
					const struct snmp_object *obj)
{
	if (filter == NULL) {
		return SNMP_VIEW_ALL;
	}

	if (filter->no_counter64 && obj->syntax == SNMP_TYPE_COUNTER64) {
		return SNMP_VIEW_NONE;
	}

	return snmp_view_subtree(filter->view, obj->oid, obj->oid_len);
}

const struct snmp_object *snmp_registry_next(const uint32_t *target, size_t target_len,
					     const struct snmp_registry_filter *filter,
					     uint32_t *inst, size_t *inst_len, void **row)
{
	struct next_ctx ctx = {.target = target, .target_len = target_len, .inst = inst};

	STRUCT_SECTION_FOREACH(snmp_object, obj) {
		enum snmp_view_coverage coverage;

		/* A target past the object, and not inside it, has nothing to offer. */
		if (!snmp_oid_has_prefix(target, target_len, obj->oid, obj->oid_len) &&
		    snmp_oid_cmp(target, target_len, obj->oid, obj->oid_len) > 0) {
			continue;
		}

		if (obj->oid_len >= CONFIG_SNMP_OID_MAX_LEN) {
			continue;
		}

		/* The rows of an object the filter leaves out are not looked at,
		 * and only those of one it leaves partly in are checked.
		 */
		coverage = filtered(filter, obj);
		if (coverage == SNMP_VIEW_NONE) {
			continue;
		}

		ctx.view = (coverage == SNMP_VIEW_SOME) ? filter->view : NULL;
		ctx.obj = obj;
		memcpy(cand, obj->oid, obj->oid_len * sizeof(uint32_t));

		if (obj->table == NULL) {
			/* The only instance of a scalar is .0 */
			cand[obj->oid_len] = 0U;
			next_offer(&ctx, obj->oid_len + 1U, NULL);
		} else {
			obj->table->foreach_row(obj->table, next_row_cb, &ctx);
		}
	}

	if (ctx.best != NULL) {
		*inst_len = ctx.inst_len;
		*row = ctx.row;
	}

	return ctx.best;
}
