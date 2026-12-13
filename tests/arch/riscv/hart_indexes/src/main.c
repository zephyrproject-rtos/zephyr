/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/riscv/hart.h>
#include <zephyr/ztest.h>

#define CLINT_NODE  DT_NODELABEL(clint)
#define MTIMER_NODE DT_NODELABEL(mtimer)
#define SECOND_HART DT_REG_ADDR(DT_PARENT(DT_IRQ_INTC_BY_IDX(CLINT_NODE, 1)))

/* Explicit indexes must override direct addressing even for hart IDs 0 and 1. */
BUILD_ASSERT(Z_RISCV_HART_MAP_REQUIRED(CLINT_NODE));
BUILD_ASSERT(Z_RISCV_HART_MAP_REQUIRED(MTIMER_NODE));

ZTEST(hart_indexes, test_boot_hart)
{
	zassert_equal(z_riscv_cpu_hart_id(0), CONFIG_RV_BOOT_HART);
	zassert_equal(IS_ENABLED(CONFIG_RISCV_HART_MASK_DEPRECATED_SET),
		      IS_ENABLED(CONFIG_TEST_RISCV_HART_MASK));
	if (IS_ENABLED(CONFIG_TEST_RISCV_HART_MASK)) {
		/* The legacy mask maps hart 3 to processor ID 1. */
		zassert_equal(arch_proc_id(), 1U);
	} else {
		zassert_equal(arch_proc_id(), CONFIG_RV_BOOT_HART);
	}

	/* A comparator programmed for the wrong hart cannot wake this thread. */
	k_sleep(K_MSEC(1));
}

ZTEST(hart_indexes, test_nonzero_base)
{
	/* A bank starting at hart 0x80 needs no mask to select registers 0 and 1. */
	static const struct z_riscv_hart_target targets[] = {
		{0x80U, UINT32_MAX},
		{0x81U, UINT32_MAX},
	};

	zassert_equal(z_riscv_hart_index(targets, ARRAY_SIZE(targets), 0x80U), 0U);
	zassert_equal(z_riscv_hart_index(targets, ARRAY_SIZE(targets), 0x81U), 1U);
}

ZTEST(hart_indexes, test_msip)
{
	static const struct z_riscv_hart_target targets[] = {
		Z_RISCV_HART_TARGETS(CLINT_NODE, RISCV_IRQ_MSOFT)
	};

	zassert_equal(z_riscv_hart_index(targets, ARRAY_SIZE(targets), 0), 0);
	zassert_equal(z_riscv_hart_index(targets, ARRAY_SIZE(targets), SECOND_HART), 3);
}

ZTEST(hart_indexes, test_mtimecmp)
{
	static const struct z_riscv_hart_target targets[] = {
		Z_RISCV_HART_TARGETS(MTIMER_NODE, DT_IRQN(MTIMER_NODE))
	};

	zassert_equal(z_riscv_hart_index(targets, ARRAY_SIZE(targets), 0), 0);
	zassert_equal(z_riscv_hart_index(targets, ARRAY_SIZE(targets), SECOND_HART), 3);
}

ZTEST_SUITE(hart_indexes, NULL, NULL, NULL, NULL, NULL);
