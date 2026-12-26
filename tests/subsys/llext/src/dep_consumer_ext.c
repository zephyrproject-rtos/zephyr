/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Imports one symbol from each of nine provider extensions */

#include <zephyr/llext/symbol.h>

extern int dep_provider_0(void);
extern int dep_provider_1(void);
extern int dep_provider_2(void);
extern int dep_provider_3(void);
extern int dep_provider_4(void);
extern int dep_provider_5(void);
extern int dep_provider_6(void);
extern int dep_provider_7(void);
extern int dep_provider_8(void);

int test_entry(void)
{
	return dep_provider_0() + dep_provider_1() + dep_provider_2() + dep_provider_3() +
	       dep_provider_4() + dep_provider_5() + dep_provider_6() + dep_provider_7() +
	       dep_provider_8();
}
EXPORT_SYMBOL(test_entry);
