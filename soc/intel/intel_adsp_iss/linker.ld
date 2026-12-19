/*
 * Copyright (c) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <xtensa/config/core-isa.h>
#include <zephyr/devicetree.h>
#include <zephyr/linker/sections.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/linker/linker-tool.h>

#define RAMABLE_REGION RAM :ram_phdr
#define ROMABLE_REGION RAM :ram_phdr

#define BOOT_START DT_REG_ADDR(DT_NODELABEL(iss_boot))
#define BOOT_END (BOOT_START + DT_REG_SIZE(DT_NODELABEL(iss_boot)))

ASSERT(XCHAL_RESET_VECTOR_VADDR == BOOT_START, "ISS profile does not match the core reset vector")
ASSERT(XCHAL_VECBASE_RESET_VADDR > BOOT_START && XCHAL_VECBASE_RESET_VADDR < BOOT_END,
       "ISS exception vectors are outside the profile boot memory")

MEMORY
{
	RESET : org = XCHAL_RESET_VECTOR_VADDR,
		len = XCHAL_VECBASE_RESET_VADDR - XCHAL_RESET_VECTOR_VADDR
	VECTORS : org = XCHAL_VECBASE_RESET_VADDR,
		  len = BOOT_END - XCHAL_VECBASE_RESET_VADDR
	RAM : org = DT_REG_ADDR(DT_CHOSEN(zephyr_sram)),
	      len = DT_REG_SIZE(DT_CHOSEN(zephyr_sram))
#ifdef CONFIG_GEN_ISR_TABLES
	IDT_LIST : org = 0, len = 0x2000
#endif
}

PHDRS
{
	reset_phdr PT_LOAD;
	vectors_phdr PT_LOAD;
	ram_phdr PT_LOAD;
	bss_phdr PT_LOAD;
}

ENTRY(CONFIG_KERNEL_ENTRY)

_rom_store_table = 0;
_memmap_vecbase_reset = ORIGIN(VECTORS);
_memmap_reset_vector = ORIGIN(RESET);
/* Flat, uncached system memory supplied by the instruction-set simulator. */
#if XCHAL_HAVE_PTP_MMU
/* MMU attributes encode execute permission separately from write permission. */
_memmap_cacheattr_reset = 0x33333333;
#else
_memmap_cacheattr_reset = 0x22222222;
#endif

SECTIONS
{
#include <zephyr/linker/rel-sections.ld>
#include <zephyr/linker/llext-sections.ld>
#ifdef CONFIG_GEN_ISR_TABLES
#include <zephyr/linker/intlist.ld>
#endif

	.reset :
	{
		KEEP(*(.ResetVector.literal .ResetVector.text))
	} >RESET :reset_phdr

#include <xtensa_vectors.ld>
	>VECTORS :vectors_phdr

	.iram0.text : ALIGN(4)
	{
		*(.iram0.literal .iram0.text)
	} >VECTORS :vectors_phdr

	.text : ALIGN(4)
	{
		_image_ram_start = .;
		__text_region_start = .;
		*(.entry.text)
		*(.init.literal)
		KEEP(*(.init))
		*(.literal .text .literal.* .text.* .stub .gnu.linkonce.t.*)
		*(.fini.literal)
		KEEP(*(.fini))
		__text_region_end = .;
	} >RAM :ram_phdr

#include <zephyr/linker/common-rom.ld>
#include <snippets-rom-sections.ld>

	.rodata : ALIGN(4)
	{
		__rodata_region_start = .;
		*(.rodata .rodata.* .gnu.linkonce.r.* .srodata .srodata.*)
#include <snippets-rodata.ld>
		. = ALIGN(4);
		_bss_table_start = .;
		LONG(__bss_start)
		LONG(__bss_end)
		_bss_table_end = .;
		__rodata_region_end = .;
		__rom_region_end = .;
	} >RAM :ram_phdr

#include <snippets-sections.ld>

	.data : ALIGN(4)
	{
		__data_start = .;
		*(.data .data.* .gnu.linkonce.d.*)
		*(.sdata .sdata.* .sdata2 .sdata2.* .gnu.linkonce.s.*)
#include <snippets-rwdata.ld>
		. = ALIGN(4);
		__data_end = .;
	} >RAM :ram_phdr

#include <snippets-data-sections.ld>
#include <zephyr/linker/common-ram.ld>
#include <snippets-ram-sections.ld>

	.noinit (NOLOAD) : ALIGN(16)
	{
		*(.noinit .noinit.*)
	} >RAM :bss_phdr

	.bss (NOLOAD) : ALIGN(8)
	{
		__bss_start = .;
		_bss_start = .;
		*(.sbss .sbss.* .scommon .dynsbss .gnu.linkonce.sb.*)
		*(.bss .bss.* .dynbss .gnu.linkonce.b.*)
		*(COMMON)
		. = ALIGN(8);
		__bss_end = .;
		_bss_end = .;
		_end = .;
		_image_ram_end = .;
	} >RAM :bss_phdr

	__stack = ORIGIN(RAM) + LENGTH(RAM);
	_heap_sentry = __stack - CONFIG_ISR_STACK_SIZE;
	ASSERT(_image_ram_end <= _heap_sentry, "ISS RAM overlaps the boot stack")

#include <zephyr/linker/debug-sections.ld>

	.xtensa.info 0 : { *(.xtensa.info) }
	.xt.insn 0 : { KEEP(*(.xt.insn .gnu.linkonce.x.*)) }
	.xt.prop 0 : { KEEP(*(.xt.prop .xt.prop.* .gnu.linkonce.prop.*)) }
	.xt.lit 0 : { KEEP(*(.xt.lit .xt.lit.* .gnu.linkonce.p.*)) }
}
