/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* One of several providers, each built with a different DEP_PROVIDER_ID */

#include <zephyr/llext/symbol.h>
#include <zephyr/sys/util.h>

#define DEP_PROVIDER_FN CONCAT(dep_provider_, DEP_PROVIDER_ID)
#define DEP_EXPORT(x)   EXPORT_SYMBOL(x)

int DEP_PROVIDER_FN(void)
{
	return DEP_PROVIDER_ID;
}
DEP_EXPORT(DEP_PROVIDER_FN);
