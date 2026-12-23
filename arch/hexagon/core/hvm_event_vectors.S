/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * HVM guest-mode event vectors.
 *
 * Zephyr runs as a guest OS under the Hexagon Virtual Machine (HVM).
 * The hypervisor dispatches events to the guest via the Guest Event
 * Vector Base (GEVB) table set by the vmsetvec trap1 call.
 *
 * GEVB layout (offsets from base):
 *   0  Reset
 *   1  Machine check
 *   2  General exception
 *   3  Debug
 *   5  Trap0 (syscall)
 *   7  Interrupt
 */

#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>
#include <hexagon_vm.h>
#include <hexagon_page_table.h>
#include <zephyr/devicetree.h>

GTEXT(__start)
GTEXT(__reset_handler)
GTEXT(_machine_check_handler)
GTEXT(_general_exception_handler)
GTEXT(_debug_handler)
GTEXT(_trap0_handler)
GTEXT(_interrupt_handler)

/*
 * Guest Event Vector Base (GEVB) table.
 *
 * The hypervisor dispatches to PC = GEVB + offset.  Each entry is a
 * single 4-byte jump instruction (packet).
 *
 *   Offset  Event
 *   ------  -----
 *   0       Reset
 *   1       Machine check
 *   2       General exception
 *   3       Debug
 *   4       (reserved)
 *   5       Trap0 (syscall)
 *   6       (reserved)
 *   7       Interrupt
 */
SECTION_FUNC(reset, __start)
	.p2align 8
	/* 0: Reset */
	jump #__reset_handler
	/* 1: Machine check */
	jump #_machine_check_handler
	/* 2: General exception */
	jump #_general_exception_handler
	/* 3: Debug */
	jump #_debug_handler
	/* 4: Reserved */
	jump #_unhandled_event
	/* 5: Trap0 (syscall) */
	jump #_trap0_handler
	/* 6: Reserved */
	jump #_unhandled_event
	/* 7: Interrupt */
	jump #_interrupt_handler


/* Main reset handler */
SECTION_FUNC(TEXT, __reset_handler)
	/*
	 * Set the guest event vector base via the HVM vmsetvec call.
	 * Under H2, trap1 is handled by the hypervisor which sets GEVB.
	 */
	r0 = ##__start
	trap1(#HEXAGON_VM_vmsetvec)

	/*
	 * Set up initial stack pointer -- must be done before
	 * _setup_page_table because allocframe needs a valid
	 * (guest-accessible) stack.  Under H2, r29 initially points
	 * to the boot-VM's stack which is outside the guest's fence
	 * range.
	 */
	r29 = ##_interrupt_stack_end

	/* Clear frame pointer */
	r30 = #0

	/* Disable FRAMELIMIT until the first thread switch loads c16. */
	r0 = #0
	c16 = r0

#ifdef CONFIG_SMP
	r0 = ##z_hexagon_gp_blocks
	gp = r0
#endif

	/*
	 * Initialize BSS section BEFORE page table setup.
	 * The page table lives in BSS (.bss.page_table), so we must
	 * zero it first, then write the PDE entries and call vmnewmap.
	 * This runs under the initial linear mapping provided by H2.
	 */
	r0 = ##__bss_start
	r1 = ##__bss_end
	r2 = #0

	/* BSS clear using word stores (BSS end is ALIGN(4)) */
	r3 = sub(r1, r0)
	r3 = lsr(r3, #2)        /* number of 4-byte words */
	p0 = cmp.gt(r3, #0)
	if (!p0) jump #_bss_done

	loop0(_bss_loop, r3)
_bss_loop:
	{
		memw(r0++#4) = r2
	} :endloop0

_bss_done:

#ifdef CONFIG_MMU
	/* MMU mappings setup -- must follow BSS init (page table is in BSS) */
	call ##_setup_page_table
#endif

	/* Jump to C initialization */
	call ##z_prep_c

	/* Should never reach here */
	jump #_hang

_mmu_error:
	jump #_fatal_error


/* Event vector table marker */
SECTION_FUNC(event_vectors, _event_vector_table)

SECTION_FUNC(TEXT, _unhandled_event)
	r0 = #0xFF
	jump ##z_hexagon_fatal_error

SECTION_FUNC(TEXT, _machine_check_handler)
	jump ##z_hexagon_enhanced_machine_check

SECTION_FUNC(TEXT, _debug_handler)
	jump ##z_hexagon_enhanced_debug

/*
 * General exception handler.
 * Route through the enhanced handler which saves full volatile context,
 * calls z_hexagon_exception_handler(), and handles preemption on exit.
 */
SECTION_FUNC(TEXT, _general_exception_handler)
	jump ##z_hexagon_enhanced_exception

/*
 * Trap0 (syscall) handler.
 * Route through the enhanced handler so that trap0 events get full
 * context save/restore.  The C handler z_hexagon_trap0_handler()
 * dispatches based on r6 (syscall number).
 */
SECTION_FUNC(TEXT, _trap0_handler)
	jump ##z_hexagon_enhanced_trap0

SECTION_FUNC(TEXT, _interrupt_handler)
	jump ##z_hexagon_enhanced_interrupt

_fatal_error:
	r0 = #2  /* VM_STOP_HALT */
	trap1(#HEXAGON_VM_vmstop)
	jump #_hang

_hang:
	jump #_hang

#ifdef CONFIG_MMU
#define HVM_KERNEL_BASE    DT_REG_ADDR(DT_NODELABEL(hvm_kernel))
#define HVM_KERNEL_SIZE    DT_REG_SIZE(DT_NODELABEL(hvm_kernel))

#if (HVM_KERNEL_SIZE % HEXAGON_MMU_L1_SIZE) != 0
#error "hvm_kernel devicetree node size must be a multiple of 4MB"
#endif

/* The image is U for user code until the kernel page table is installed */
#define IMAGE_BLOCK_ATTR                                                                           \
	HEXAGON_BLOCK_PDE(0, __HVM_PTE_R | __HVM_PTE_W | __HVM_PTE_X | __HVM_PTE_U,               \
			  __HEXAGON_C_WB_L2)

SECTION_FUNC(TEXT, _setup_page_table)
	allocframe(#8)

	/*
	 * Uses only r0-r15, as __reset_handler calls this before the C runtime
	 * is up and r16-r27 must be preserved.
	 *
	 * r5 holds the page table base throughout, r6 the number of 4MB blocks
	 * to map, r7 the first 4MB block of the image and r8 that block's PDE.
	 */
	r5 = ##_hexagon_page_table

	/* Leave unmapped L1 entries invalid, not 4KB entries at address 0 */
	r0 = r5
	r1 = #HVM_PDE_S_INVALID
	r2 = ##HEXAGON_MMU_L1_ENTRIES
	loop0(_invalid_loop, r2)
_invalid_loop:
	{
		memw(r0++#4) = r1
	} :endloop0

	/* Count blocks from the first block's base, not __start */
	r2 = ##(~(HEXAGON_MMU_L1_SIZE - 1))
	r7 = ##__start
	r7 = and(r7, r2)

	r1 = ##_image_ram_end
	r1 = sub(r1, r7)
	r1 = add(r1, ##(HEXAGON_MMU_L1_SIZE - 1))
	r6 = lsr(r1, #HEXAGON_MMU_L1_SHIFT)

	r8 = add(r7, ##IMAGE_BLOCK_ATTR)
	r0 = r7
	call #_map_blocks

#if DT_HAS_CHOSEN(zephyr_console)
	r0 = add(r5, #HEXAGON_CONSOLE_PDE_OFFSET)
	r1 = ##HEXAGON_BLOCK_PDE(HEXAGON_CONSOLE_BLOCK_BASE, HEXAGON_CONSOLE_BLOCK_PERMS,
				 __HEXAGON_C_DEV)
	memw(r0+#0) = r1
#endif

	/* Map HVM kernel code and data */
	r0 = ##HVM_KERNEL_BASE
	r6 = ##(HVM_KERNEL_SIZE >> HEXAGON_MMU_L1_SHIFT)
	r8 = ##HEXAGON_BLOCK_PDE(HVM_KERNEL_BASE, HEXAGON_HVM_BLOCK_PERMS, __HEXAGON_C_WB_L2)
	call #_map_blocks

	/* Use trap1 for vmnewmap -- handled by the hypervisor */
	r0 = r5
	r1 = #VM_TRANS_TYPE_TABLE
	r2 = #VM_TLB_INVALIDATE_TRUE
	trap1(#HEXAGON_VM_vmnewmap)

	p0 = cmp.eq(r0, #0)
	if (!p0) jump #_mmu_error

	deallocframe
	jumpr r31

/* Write r6 consecutive 4MB block PDEs, the first r8, from VA r0 */
_map_blocks:
	r0 = lsr(r0, #HEXAGON_MMU_L1_SHIFT)
	r0 = addasl(r5, r0, #2)
	r1 = r8
	r2 = ##HEXAGON_MMU_L1_SIZE

	p0 = cmp.gt(r6, #0)
	if (!p0) jumpr r31

	loop0(_pte_loop, r6)
_pte_loop:
	{
		memw(r0++#4) = r1
		r1 = add(r1, r2)
	} :endloop0

	jumpr r31

	.section .bss.page_table, "aw", @nobits
	.align 4096
_hexagon_page_table:
	.skip (HEXAGON_MMU_L1_ENTRIES * HEXAGON_MMU_PDE_SIZE)
#endif /* CONFIG_MMU */
