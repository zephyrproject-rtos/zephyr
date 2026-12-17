/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_VACM_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_VACM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/snmp.h>

#include "snmp_agent.h"

/* The viewType of RFC 3415: the operation a view is for. */
enum snmp_view_type {
	SNMP_VIEW_READ,
	SNMP_VIEW_WRITE,
	SNMP_VIEW_NOTIFY,
};

/* How much of a subtree a view contains. */
enum snmp_view_coverage {
	SNMP_VIEW_NONE,
	SNMP_VIEW_SOME,
	SNMP_VIEW_ALL,
};

/*
 * The access of a principal without a policy of view-based access control:
 * SNMP_SECURITY_NAME_WRITE may read and write every object,
 * SNMP_SECURITY_NAME_READ may read it, and every receiver gets every
 * notification.
 */
static inline bool snmp_access_builtin(const struct snmp_principal *principal,
				       enum snmp_view_type type)
{
	const char *name = principal->security_name;

	switch (type) {
	case SNMP_VIEW_READ:
		return strcmp(name, SNMP_SECURITY_NAME_WRITE) == 0 ||
		       strcmp(name, SNMP_SECURITY_NAME_READ) == 0;
	case SNMP_VIEW_WRITE:
		return strcmp(name, SNMP_SECURITY_NAME_WRITE) == 0;
	case SNMP_VIEW_NOTIFY:
		return true;
	default:
		return false;
	}
}

#if defined(CONFIG_SNMP_VACM)
/* The policy, NULL for none. A request or a notification uses the one that
 * it began with instead.
 */
const struct snmp_vacm_config *snmp_vacm_policy(void);

/*
 * Steps 1 to 4 of isAccessAllowed of RFC 3415: whether the principal has a
 * view of the type in a policy, which is then in *view, NULL for every
 * object. Without a policy, NULL, the access is that of
 * snmp_access_builtin(). The policy is the one that a request or a
 * notification began with.
 */
bool snmp_access_view(const struct snmp_vacm_config *policy, const struct snmp_principal *principal,
		      enum snmp_view_type type, const struct snmp_view **view);

/* Step 5: whether an object identifier is in a view. NULL is every object. */
bool snmp_view_contains(const struct snmp_view *view, const uint32_t *oid, size_t len);

/* How much of the subtree below prefix, not prefix itself, a view contains.
 * NULL is every object.
 */
enum snmp_view_coverage snmp_view_subtree(const struct snmp_view *view, const uint32_t *prefix,
					  size_t len);
#else
static inline const struct snmp_vacm_config *snmp_vacm_policy(void)
{
	return NULL;
}

static inline bool snmp_access_view(const struct snmp_vacm_config *policy,
				    const struct snmp_principal *principal,
				    enum snmp_view_type type, const struct snmp_view **view)
{
	ARG_UNUSED(policy);

	*view = NULL;

	return snmp_access_builtin(principal, type);
}

static inline bool snmp_view_contains(const struct snmp_view *view, const uint32_t *oid, size_t len)
{
	ARG_UNUSED(view);
	ARG_UNUSED(oid);
	ARG_UNUSED(len);

	return true;
}

static inline enum snmp_view_coverage snmp_view_subtree(const struct snmp_view *view,
							const uint32_t *prefix, size_t len)
{
	ARG_UNUSED(view);
	ARG_UNUSED(prefix);
	ARG_UNUSED(len);

	return SNMP_VIEW_ALL;
}
#endif /* CONFIG_SNMP_VACM */

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_VACM_H_ */
