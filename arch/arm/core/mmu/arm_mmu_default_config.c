/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <zephyr/toolchain.h>
#include <zephyr/arch/arm/mmu/arm_mmu.h>

/*
 * Empty default for SoCs without extra MMU regions. It lives apart from
 * arm_mmu.c so that the compiler cannot fold it into the read sites there.
 */
const struct arm_mmu_config mmu_config __weak = {
	.num_regions = 0,
	.mmu_regions = NULL,
};
