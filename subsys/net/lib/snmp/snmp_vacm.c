/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The View-based Access Control Model of RFC 3415 for a policy the
 * application sets: the decisions of isAccessAllowed, without the MIB
 * objects that would configure them.
 */

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>

#include "snmp_agent.h"
#include "snmp_vacm.h"

/* Longest mask of a family, vacmViewTreeFamilyMask (SIZE (0..16)) */
#define MASK_MAX_LEN 16U

/* The policy, NULL for none, replaced after snmp_access_replace_begin() */
static const struct snmp_vacm_config *vacm_config;

/* Whether a name is an SnmpAdminString (SIZE(1..32)). */
static bool name_valid(const char *name)
{
	size_t len;

	if (name == NULL) {
		return false;
	}

	len = strlen(name);

	return len > 0U && len <= SNMP_SECURITY_NAME_MAX_LEN;
}

static bool model_valid(enum snmp_security_model model, bool any)
{
	switch (model) {
	case SNMP_SECURITY_MODEL_ANY:
		return any;
	case SNMP_SECURITY_MODEL_V1:
	case SNMP_SECURITY_MODEL_V2C:
		return true;
	default:
		return false;
	}
}

static bool groups_valid(const struct snmp_vacm_group *groups, size_t count)
{
	for (size_t i = 0U; i < count; i++) {
		const struct snmp_vacm_group *group = &groups[i];

		if (!model_valid(group->security_model, false) ||
		    !name_valid(group->security_name) || !name_valid(group->group_name)) {
			return false;
		}

		for (size_t j = 0U; j < i; j++) {
			if (groups[j].security_model == group->security_model &&
			    strcmp(groups[j].security_name, group->security_name) == 0) {
				return false;
			}
		}
	}

	return true;
}

static bool access_valid(const struct snmp_vacm_access *access, size_t count)
{
	for (size_t i = 0U; i < count; i++) {
		const struct snmp_vacm_access *entry = &access[i];

		if (!name_valid(entry->group_name) || !model_valid(entry->security_model, true) ||
		    (entry->read_view != NULL && !name_valid(entry->read_view)) ||
		    (entry->write_view != NULL && !name_valid(entry->write_view)) ||
		    (entry->notify_view != NULL && !name_valid(entry->notify_view))) {
			return false;
		}

		for (size_t j = 0U; j < i; j++) {
			if (access[j].security_model == entry->security_model &&
			    strcmp(access[j].group_name, entry->group_name) == 0) {
				return false;
			}
		}
	}

	return true;
}

static bool family_valid(const struct snmp_view_family *family)
{
	if ((family->subtree == NULL && family->subtree_len != 0U) ||
	    family->subtree_len > CONFIG_SNMP_OID_MAX_LEN) {
		return false;
	}

	return (family->mask != NULL || family->mask_len == 0U) && family->mask_len <= MASK_MAX_LEN;
}

static bool view_valid(const struct snmp_view *view)
{
	if (!name_valid(view->name) || (view->families == NULL && view->family_count != 0U)) {
		return false;
	}

	for (size_t i = 0U; i < view->family_count; i++) {
		const struct snmp_view_family *family = &view->families[i];

		if (!family_valid(family)) {
			return false;
		}

		for (size_t j = 0U; j < i; j++) {
			const struct snmp_view_family *other = &view->families[j];

			if (snmp_oid_cmp(other->subtree, other->subtree_len, family->subtree,
					 family->subtree_len) == 0) {
				return false;
			}
		}
	}

	return true;
}

static bool views_valid(const struct snmp_view *views, size_t count)
{
	for (size_t i = 0U; i < count; i++) {
		if (!view_valid(&views[i])) {
			return false;
		}

		for (size_t j = 0U; j < i; j++) {
			if (strcmp(views[j].name, views[i].name) == 0) {
				return false;
			}
		}
	}

	return true;
}

static int validate(const struct snmp_vacm_config *config)
{
	if ((config->groups == NULL && config->group_count != 0U) ||
	    (config->access == NULL && config->access_count != 0U) ||
	    (config->views == NULL && config->view_count != 0U)) {
		return -EINVAL;
	}

	if (!groups_valid(config->groups, config->group_count) ||
	    !access_valid(config->access, config->access_count) ||
	    !views_valid(config->views, config->view_count)) {
		return -EINVAL;
	}

	return 0;
}

/* The access entry of a group for a security model: one of the model if
 * there is one, else one for any model, else NULL.
 */
static const struct snmp_vacm_access *find_access(const struct snmp_vacm_config *config,
						  const char *group_name,
						  enum snmp_security_model model)
{
	const struct snmp_vacm_access *any = NULL;

	for (size_t i = 0U; i < config->access_count; i++) {
		const struct snmp_vacm_access *entry = &config->access[i];

		if (strcmp(entry->group_name, group_name) != 0) {
			continue;
		}

		if (entry->security_model == model) {
			return entry;
		}

		if (entry->security_model == SNMP_SECURITY_MODEL_ANY) {
			any = entry;
		}
	}

	return any;
}

int snmp_agent_set_vacm(const struct snmp_vacm_config *config)
{
	int ret;

	if (config != NULL && validate(config) != 0) {
		return -EINVAL;
	}

	ret = snmp_access_replace_begin();
	if (ret != 0) {
		return ret;
	}

	vacm_config = config;
	snmp_access_replace_end();

	return 0;
}

/* Steps 2 to 4 of isAccessAllowed for a policy */
static bool policy_view(const struct snmp_vacm_config *config,
			const struct snmp_principal *principal, enum snmp_view_type type,
			const struct snmp_view **view)
{
	/* The view of a name the policy has no view of: no object is in it. */
	static const struct snmp_view empty_view;
	const struct snmp_vacm_access *access;
	const char *group_name = NULL;
	const char *view_name;

	/* Step 2: noGroupName */
	for (size_t i = 0U; i < config->group_count; i++) {
		const struct snmp_vacm_group *group = &config->groups[i];

		if (group->security_model == principal->security_model &&
		    strcmp(group->security_name, principal->security_name) == 0) {
			group_name = group->group_name;
			break;
		}
	}

	if (group_name == NULL) {
		return false;
	}

	/* Step 3: noAccessEntry */
	access = find_access(config, group_name, principal->security_model);
	if (access == NULL) {
		return false;
	}

	/* Step 4: noSuchView */
	switch (type) {
	case SNMP_VIEW_WRITE:
		view_name = access->write_view;
		break;
	case SNMP_VIEW_NOTIFY:
		view_name = access->notify_view;
		break;
	default:
		view_name = access->read_view;
		break;
	}

	if (view_name == NULL) {
		return false;
	}

	/* A view name that no view of the policy has is no noSuchView: as the
	 * description of vacmViewTreeFamilyEntry of RFC 3415 says, "that view
	 * may be thought of as consisting of the empty set of view subtrees".
	 */
	*view = &empty_view;
	for (size_t i = 0U; i < config->view_count; i++) {
		if (strcmp(config->views[i].name, view_name) == 0) {
			*view = &config->views[i];
			break;
		}
	}

	return true;
}

const struct snmp_vacm_config *snmp_vacm_policy(void)
{
	return vacm_config;
}

bool snmp_access_view(const struct snmp_vacm_config *policy, const struct snmp_principal *principal,
		      enum snmp_view_type type, const struct snmp_view **view)
{
	*view = NULL;

	if (policy == NULL) {
		return snmp_access_builtin(principal, type);
	}

	return policy_view(policy, principal, type, view);
}

/* Whether the mask of a family keeps sub-identifier i; a missing bit is 1. */
static bool in_mask(const struct snmp_view_family *family, size_t i)
{
	if (i / 8U >= family->mask_len) {
		return true;
	}

	return (family->mask[i / 8U] & BIT(7U - (i % 8U))) != 0U;
}

/* Whether the first len sub-identifiers of oid match the subtree of a
 * family where its mask keeps them. The subtree has at least len.
 */
static bool matches(const struct snmp_view_family *family, const uint32_t *oid, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		if (in_mask(family, i) && oid[i] != family->subtree[i]) {
			return false;
		}
	}

	return true;
}

/* Whether family a decides before family b, NULL when there is none yet. */
static bool decides_before(const struct snmp_view_family *a, const struct snmp_view_family *b)
{
	if (b == NULL) {
		return true;
	}

	if (a->subtree_len != b->subtree_len) {
		return a->subtree_len > b->subtree_len;
	}

	return snmp_oid_cmp(a->subtree, a->subtree_len, b->subtree, b->subtree_len) > 0;
}

/* The family that decides about oid, NULL when no family contains it. */
static const struct snmp_view_family *deciding_family(const struct snmp_view *view,
						      const uint32_t *oid, size_t len)
{
	const struct snmp_view_family *best = NULL;

	for (size_t i = 0U; i < view->family_count; i++) {
		const struct snmp_view_family *family = &view->families[i];

		if (family->subtree_len <= len && matches(family, oid, family->subtree_len) &&
		    decides_before(family, best)) {
			best = family;
		}
	}

	return best;
}

bool snmp_view_contains(const struct snmp_view *view, const uint32_t *oid, size_t len)
{
	const struct snmp_view_family *family;

	if (view == NULL) {
		return true;
	}

	family = deciding_family(view, oid, len);

	return family != NULL && !family->excluded;
}

enum snmp_view_coverage snmp_view_subtree(const struct snmp_view *view, const uint32_t *prefix,
					  size_t len)
{
	const struct snmp_view_family *decides;
	bool in_below = false;
	bool out_below = false;
	bool included;

	if (view == NULL) {
		return SNMP_VIEW_ALL;
	}

	/* The families that contain prefix contain every identifier below it
	 * as well, and so does a family whose subtree is one sub-identifier
	 * longer when its mask leaves that one out. The one of them that
	 * decides first decides about every identifier below prefix, unless
	 * another family that can contain some of them decides before it.
	 */
	decides = deciding_family(view, prefix, len);

	for (size_t i = 0U; i < view->family_count; i++) {
		const struct snmp_view_family *family = &view->families[i];

		if (family->subtree_len == len + 1U && matches(family, prefix, len) &&
		    !in_mask(family, len) && decides_before(family, decides)) {
			decides = family;
		}
	}

	included = (decides != NULL && !decides->excluded);

	for (size_t i = 0U; i < view->family_count; i++) {
		const struct snmp_view_family *family = &view->families[i];

		if (family != decides && family->subtree_len > len &&
		    matches(family, prefix, len) && decides_before(family, decides)) {
			if (family->excluded) {
				out_below = true;
			} else {
				in_below = true;
			}
		}
	}

	if (included && !out_below) {
		return SNMP_VIEW_ALL;
	}

	if (!included && !in_below) {
		return SNMP_VIEW_NONE;
	}

	return SNMP_VIEW_SOME;
}
