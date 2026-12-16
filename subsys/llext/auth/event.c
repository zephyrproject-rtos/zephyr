/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/sys/util.h>

#include "auth_priv.h"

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
