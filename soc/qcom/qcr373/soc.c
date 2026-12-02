/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/arch/riscv/sys_io.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/sys/util.h>

#define QCR373_CORE_ID_AP 0xa900a900U
#define QCR373_CORE_ID_NP 0xf900f900U

uint8_t qcr373_get_core_type(void)
{
	const uintptr_t core_id_addr = DT_REG_ADDR(DT_NODELABEL(core_id));

	switch (sys_read32(core_id_addr)) {
		case QCR373_CORE_ID_AP:
			return QCR373_CORE_AP;
		case QCR373_CORE_ID_NP:
			return QCR373_CORE_NP;
		default:
			return QCR373_CORE_MAX;
	}
}

#ifdef CONFIG_SOC_EARLY_INIT_HOOK
#define QCR373_MCACHE_CTL 0x7ca
#define QCR373_MCACHE_CTL_IC_EN BIT(0)

void soc_early_init_hook(void)
{
	/* The direct XIP boot path can leave the AP instruction cache disabled. */
	csr_set(QCR373_MCACHE_CTL, QCR373_MCACHE_CTL_IC_EN);
	__asm__ volatile("fence.i" ::: "memory");
}
#endif
