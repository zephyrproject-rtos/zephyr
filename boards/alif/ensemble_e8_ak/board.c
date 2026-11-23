/*
 * Copyright (c) 2026 Alif Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/platform/hooks.h>
#include <zephyr/sys/device_mmio.h>

#if defined(CONFIG_BOARD_EARLY_INIT_HOOK)
void board_early_init_hook(void)
{
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(i3c0)) || \
	DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpi3c0))
	const size_t vbat_size = DT_REG_SIZE_BY_NAME(DT_NODELABEL(clockctrl), vbat);
	mm_reg_t vbat_base;

	/*
	 * On-board I3C slaves are wired to Flex GPIO pins.
	 * So, select 1.8V for the Flex pins.
	 */
	device_map(&vbat_base,
		   DT_REG_ADDR_BY_NAME(DT_NODELABEL(clockctrl), vbat),
		   vbat_size, K_MEM_CACHE_NONE);
	sys_set_bits(vbat_base, BIT(0));
	device_unmap(vbat_base, vbat_size);
#endif
}
#endif /* CONFIG_BOARD_EARLY_INIT_HOOK */
