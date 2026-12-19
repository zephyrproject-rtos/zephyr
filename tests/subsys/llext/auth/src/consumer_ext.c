/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/llext/symbol.h>

extern int provided(void);

int consume(void)
{
	return provided() + 1;
}
EXPORT_SYMBOL(consume);
