/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>

#include "auth_priv.h"

LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

const char *llext_auth_outcome_str(enum llext_auth_outcome outcome)
{
	static const char *const outcome_names[] = {
		[LLEXT_AUTH_ACCEPTED] = "ACCEPTED",
		[LLEXT_AUTH_PERMISSIVE_ACCEPT] = "PERMISSIVE_ACCEPT",
		[LLEXT_AUTH_UNSIGNED] = "UNSIGNED",
		[LLEXT_AUTH_FORMAT] = "FORMAT",
		[LLEXT_AUTH_TOO_LARGE] = "TOO_LARGE",
		[LLEXT_AUTH_BAD_HASH] = "BAD_HASH",
		[LLEXT_AUTH_NO_ANCHOR] = "NO_ANCHOR",
		[LLEXT_AUTH_ALG_MISMATCH] = "ALG_MISMATCH",
		[LLEXT_AUTH_BAD_SIG] = "BAD_SIG",
		[LLEXT_AUTH_CHUNK_MISMATCH] = "CHUNK_MISMATCH",
		[LLEXT_AUTH_RESERVED_FIELD] = "RESERVED_FIELD",
		[LLEXT_AUTH_NAMESPACE] = "NAMESPACE",
		[LLEXT_AUTH_BELOW_FLOOR] = "BELOW_FLOOR",
		[LLEXT_AUTH_ABI] = "ABI",
		[LLEXT_AUTH_NAME_BOUND] = "NAME_BOUND",
		[LLEXT_AUTH_NAME_DENIED] = "NAME_DENIED",
		[LLEXT_AUTH_IDENTITY_LOADED] = "IDENTITY_LOADED",
		[LLEXT_AUTH_IMPORT_DENIED] = "IMPORT_DENIED",
		[LLEXT_AUTH_LINK_AMBIGUOUS] = "LINK_AMBIGUOUS",
		[LLEXT_AUTH_LINK] = "LINK",
		[LLEXT_AUTH_IO] = "IO",
		[LLEXT_AUTH_NO_MEM] = "NO_MEM",
		[LLEXT_AUTH_CRYPTO] = "CRYPTO",
		[LLEXT_AUTH_STORAGE] = "STORAGE",
		[LLEXT_AUTH_COMMITTED] = "COMMITTED",
	};

	BUILD_ASSERT(ARRAY_SIZE(outcome_names) == (size_t)LLEXT_AUTH_COMMITTED + 1U);

	if ((size_t)outcome >= ARRAY_SIZE(outcome_names)) {
		return "UNKNOWN";
	}

	return outcome_names[outcome];
}

int llext_auth_errno(enum llext_auth_outcome outcome)
{
	switch (outcome) {
	case LLEXT_AUTH_ACCEPTED:
	case LLEXT_AUTH_PERMISSIVE_ACCEPT:
	case LLEXT_AUTH_UNSIGNED:
	case LLEXT_AUTH_COMMITTED:
		return 0;
	case LLEXT_AUTH_TOO_LARGE:
		return -EFBIG;
	case LLEXT_AUTH_IO:
	case LLEXT_AUTH_CRYPTO:
	case LLEXT_AUTH_STORAGE:
		return -EIO;
	case LLEXT_AUTH_RESERVED_FIELD:
	case LLEXT_AUTH_NAMESPACE:
	case LLEXT_AUTH_BELOW_FLOOR:
	case LLEXT_AUTH_NAME_BOUND:
	case LLEXT_AUTH_NAME_DENIED:
	case LLEXT_AUTH_IDENTITY_LOADED:
	case LLEXT_AUTH_IMPORT_DENIED:
		return -EACCES;
	case LLEXT_AUTH_ABI:
	case LLEXT_AUTH_LINK_AMBIGUOUS:
	case LLEXT_AUTH_LINK:
		return -ENOEXEC;
	case LLEXT_AUTH_NO_MEM:
		return -ENOMEM;
	default:
		return -EBADMSG;
	}
}

static void log_event(const struct llext_auth_event *evt)
{
	const char *anchor = NULL;

	if (evt->info != NULL) {
		anchor = llext_auth_anchor_name(evt->info->anchor);
	}

	if (anchor == NULL) {
		anchor = "-";
	}

	switch (evt->outcome) {
	case LLEXT_AUTH_ACCEPTED:
	case LLEXT_AUTH_COMMITTED:
		LOG_INF("%s: %s (anchor %s, counter %u)", evt->name,
			llext_auth_outcome_str(evt->outcome), anchor,
			evt->info != NULL ? evt->info->counter : 0U);
		break;
	case LLEXT_AUTH_PERMISSIVE_ACCEPT:
	case LLEXT_AUTH_UNSIGNED:
		LOG_WRN("%s: %s (%s), UNVERIFIED", evt->name, llext_auth_outcome_str(evt->outcome),
			llext_auth_outcome_str(evt->overridden));
		break;
	default:
		LOG_ERR("%s: rejected, %s (anchor %s)", evt->name,
			llext_auth_outcome_str(evt->outcome), anchor);
		break;
	}
}

void llext_auth_emit(enum llext_auth_outcome outcome, enum llext_auth_outcome overridden,
		     bool verified, const char *name, const struct llext_auth_info *info,
		     const uint8_t *keyhash)
{
	const struct llext_auth_event evt = {
		.outcome = outcome,
		.overridden = overridden,
		.verified = verified,
		.name = name,
		.info = info,
		.keyhash = keyhash,
	};

	log_event(&evt);

	STRUCT_SECTION_FOREACH(llext_auth_event_handler, h) {
		h->fn(&evt);
	}
}
