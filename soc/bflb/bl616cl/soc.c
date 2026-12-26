/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Bouffalo Lab RISC-V MCU series initialization code
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/cache.h>

#include <bflb_soc.h>
#include <glb_reg.h>
#include <hbn_reg.h>
#include <pds_reg.h>

#define SYSMAP_BASE			0xEFFFF000UL
#define SYSMAP_BASE_SHIFT		(12)
#define SYSMAP_ATTR_STRONG_ORDER	BIT(4)
#define SYSMAP_ATTR_CACHE_ABLE		BIT(3)
#define SYSMAP_ATTR_BUFFER_ABLE		BIT(2)
#define SYSMAP_ADDR_OFFSET		0x0
#define SYSMAP_FLAGS_OFFSET		0x4
#define SYSMAP_ENTRY_OFFSET		0x8

/* EM_SEL selects WRAM banks for BLE exchange memory */
#define BLE_EM_SEL_16K 0x1U
#define BLE_EM_SEL_32K 0x3U

/* Initialize memory regions */
void system_sysmap_init(void)
{
	uintptr_t sysmap_base = SYSMAP_BASE;

	/* 1. 0x00000000~0x62FC0000: Strong-Order, Non-Cacheable, Non-Bufferable */
	sys_write32(BL616CL_OCRAM_CACHEABLE_BASE >> SYSMAP_BASE_SHIFT,
		    (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_STRONG_ORDER, (sysmap_base + SYSMAP_FLAGS_OFFSET));
	sysmap_base += SYSMAP_ENTRY_OFFSET;

	/* 2. ocram 0x60FC0000~0x60FF8000: Weak-Order, Cacheable, Bufferable */
	sys_write32(BL616CL_WRAM_CACHEABLE_BASE >> SYSMAP_BASE_SHIFT,
		    (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_CACHE_ABLE | SYSMAP_ATTR_BUFFER_ABLE,
		    (sysmap_base + SYSMAP_FLAGS_OFFSET));
	sysmap_base += SYSMAP_ENTRY_OFFSET;

	/* 3. wram 0x60FF8000~0x61020000: Weak-Order, Cacheable, Bufferable */
	sys_write32(BL616CL_WRAM_CACHEABLE_END
		>> SYSMAP_BASE_SHIFT, (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_CACHE_ABLE | SYSMAP_ATTR_BUFFER_ABLE,
		    (sysmap_base + SYSMAP_FLAGS_OFFSET));
	sysmap_base += SYSMAP_ENTRY_OFFSET;

	/* 4. rom/empty 0x61020000~0x80000000: Strong-Order, Non-Cacheable, Non-Bufferable */
	sys_write32(BL616CL_FLASH_XIP_BASE
		>> SYSMAP_BASE_SHIFT, (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_STRONG_ORDER, (sysmap_base + SYSMAP_FLAGS_OFFSET));
	sysmap_base += SYSMAP_ENTRY_OFFSET;

	/* 5. flashes (2x64M) 0x80000000~0x88000000: Weak-Order, Cacheable, Non-Bufferable */
	sys_write32(BL616CL_FLASH2_XIP_END >> SYSMAP_BASE_SHIFT,
		    (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_CACHE_ABLE, (sysmap_base + SYSMAP_FLAGS_OFFSET));
	sysmap_base += SYSMAP_ENTRY_OFFSET;

	/* 6. psram(128M (4M)) 0x88000000~0x90000000(0xA8400000):
	 * Weak-Order, Cacheable, Bufferable
	 */
	sys_write32(BL616CL_PSRAM_END >> SYSMAP_BASE_SHIFT,
		    (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_CACHE_ABLE | SYSMAP_ATTR_BUFFER_ABLE,
		    (sysmap_base + SYSMAP_FLAGS_OFFSET));
	sysmap_base += SYSMAP_ENTRY_OFFSET;

	/* 7. others: Strong-Order, Non-Cacheable, Non-Bufferable */
	sys_write32(0xFFFFF000U >> SYSMAP_BASE_SHIFT, (sysmap_base + SYSMAP_ADDR_OFFSET));
	sys_write32(SYSMAP_ATTR_STRONG_ORDER, (sysmap_base + SYSMAP_FLAGS_OFFSET));
}

static void enable_branchpred(bool yes)
{
	uint32_t tmp;

	__asm__ volatile (
		"fence\n"
		"fence.i\n"
	);
	__asm__ volatile(
		"csrr %0, 0x7C1"
		: "=r"(tmp));
	if (yes) {
		tmp |= (1 << 5) | (1 << 12);
	} else {
		tmp &= ~((1 << 5) | (1 << 12));
	}
	__asm__ volatile(
		"csrw 0x7C1, %0"
		:
		: "r"(tmp));
	__asm__ volatile (
		"fence\n"
		"fence.i\n"
	);
}

static void enable_thead_isa_ext(void)
{
	uint32_t tmp;

	__asm__ volatile(
		"csrr %0, 0x7C0"
		: "=r"(tmp));
	tmp |= (1 << 22);
	__asm__ volatile(
		"csrw 0x7C0, %0"
		:
		: "r"(tmp));
}

static void set_thead_enforce_aligned(bool enable)
{
	uint32_t tmp;

	__asm__ volatile(
		"csrr %0, 0x7C0"
		: "=r"(tmp));
	if (enable) {
		tmp &= ~(1 << 15);
	} else {
		tmp |= (1 << 15);
	}
	__asm__ volatile(
		"csrw 0x7C0, %0"
		:
		: "r"(tmp));
}

static void disable_interrupt_autostacking(void)
{
	uint32_t tmp;

	__asm__ volatile(
		"csrr %0, 0x7E1"
		: "=r"(tmp));
	tmp &= ~(0x3 << 16);
	__asm__ volatile(
		"csrw 0x7E1, %0"
		:
		: "r"(tmp));
}

void arch_cache_init(void)
{
	enable_thead_isa_ext();
	set_thead_enforce_aligned(false);
	sys_cache_data_enable();
	enable_branchpred(true);
	sys_cache_instr_enable();
	disable_interrupt_autostacking();
	sys_cache_data_flush_and_invd_all();
	sys_cache_instr_invd_all();
}

void soc_early_init_hook(void)
{
	uint32_t key;

	key = irq_lock();

	system_sysmap_init();

	/* reset uart signals */
	sys_write32(0xffffffffU, GLB_BASE + GLB_UART_CFG1_OFFSET);
	sys_write32(0x0000ffffU, GLB_BASE + GLB_UART_CFG2_OFFSET);

	irq_unlock(key);
}

void soc_prep_hook(void)
{
	uint32_t tmp;

	tmp = sys_read32(GLB_BASE + GLB_SRAM_CFG3_OFFSET);
	tmp &= GLB_EM_SEL_UMSK;
#if defined(CONFIG_BT_BFLB_BL616CL)
	if (IS_ENABLED(CONFIG_BFLB_BL616CL_BLE_EM_32K)) {
		tmp |= (BLE_EM_SEL_32K << GLB_EM_SEL_POS);
	} else {
		tmp |= (BLE_EM_SEL_16K << GLB_EM_SEL_POS);
	}
#endif
	sys_write32(tmp, GLB_BASE + GLB_SRAM_CFG3_OFFSET);
}
