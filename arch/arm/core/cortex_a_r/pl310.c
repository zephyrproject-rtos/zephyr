/*
 * Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * ARM L2C-310 (PL310) outer (L2) cache controller.
 *
 * Generic ARM IP shared across many platforms (Zynq-7000, i.MX6, Ux500,
 * RZA2M, ...). This driver programs the controller and provides the arch
 * outer-cache hooks (z_arm_outer_cache_*) so that, on a Cortex-A/R core, every
 * L1 maintenance op is paired with the matching L2 op for DMA correctness.
 *
 * It deliberately does NOT implement the cache_data_* API and does NOT select
 * CACHE_HAS_DRIVER: this is the outer level; the CPU-integrated L1 cache keeps
 * owning cache_data_*. It exposes no public API either - the maintenance ops
 * and the enable reach callers only through the arch outer-cache hooks in
 * <cortex_a_r/outer_cache.h>. Platform-specific values (base, aux straps, RAM
 * latencies) come from the arm,pl310-cache devicetree node.
 */

#define DT_DRV_COMPAT arm_pl310_cache

#include <stdbool.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <kernel_arch_interface.h>

#include <cortex_a_r/outer_cache.h>

#define PL310_LINE_SIZE 32U

/* Register offsets */
#define PL310_CTRL              0x100
#define PL310_AUX_CTRL          0x104
#define PL310_TAG_RAM_CTRL      0x108
#define PL310_DATA_RAM_CTRL     0x10C
#define PL310_INT_CLEAR         0x220
#define PL310_CACHE_SYNC        0x730
#define PL310_INV_LINE_PA       0x770
#define PL310_INV_WAY           0x77C
#define PL310_CLEAN_LINE_PA     0x7B0
#define PL310_CLEAN_WAY         0x7BC
#define PL310_CLEAN_INV_LINE_PA 0x7F0
#define PL310_CLEAN_INV_WAY     0x7FC

/* CTRL bit 0: L2 cache enable */
#define PL310_CTRL_ENABLE BIT(0)

/* All nine PL310 interrupt sources (bits 8:0), write-1-to-clear */
#define PL310_INT_ALL GENMASK(8, 0)

/* AUX_CTRL bit 22: Shared Attribute Override Enable */
#define PL310_AUX_SHARED_OVERRIDE BIT(22)

/* AUX_CTRL associativity strap (bit 16): 0 = 8-way, 1 = 16-way */
#define PL310_AUX_ASSOCIATIVITY BIT(16)

#define PL310_NODE DT_DRV_INST(0)

#define PL310_BASE             ((uintptr_t)DT_REG_ADDR(PL310_NODE))
#define PL310_HAS_TAG_LATENCY  DT_INST_NODE_HAS_PROP(0, arm_tag_latency)
#define PL310_HAS_DATA_LATENCY DT_INST_NODE_HAS_PROP(0, arm_data_latency)

/*
 * Latency Control register field packing (Tag and Data RAM Latency Control
 * registers share the same layout): SETUP[2:0], RD[6:4], WR[10:8], each
 * holding (cycles - 1). Matches Linux's cache-l2x0.c L310_LATENCY_CTRL_*().
 */
#define PL310_LATENCY_SETUP_SHIFT 0
#define PL310_LATENCY_RD_SHIFT    4
#define PL310_LATENCY_WR_SHIFT    8

#define PL310_LATENCY_REG(rd, wr, setup)                                                           \
	((((rd) - 1U) << PL310_LATENCY_RD_SHIFT) | (((wr) - 1U) << PL310_LATENCY_WR_SHIFT) |       \
	 (((setup) - 1U) << PL310_LATENCY_SETUP_SHIFT))

#define PL310_LATENCY_OK(prop)                                                                     \
	(DT_INST_PROP_LEN(0, prop) == 3 && IN_RANGE(DT_INST_PROP_BY_IDX(0, prop, 0), 1, 8) &&     \
	 IN_RANGE(DT_INST_PROP_BY_IDX(0, prop, 1), 1, 8) &&                                        \
	 IN_RANGE(DT_INST_PROP_BY_IDX(0, prop, 2), 1, 8))

#if PL310_HAS_TAG_LATENCY
BUILD_ASSERT(PL310_LATENCY_OK(arm_tag_latency), "arm,tag-latency: three cycle counts, 1 to 8");
#endif
#if PL310_HAS_DATA_LATENCY
BUILD_ASSERT(PL310_LATENCY_OK(arm_data_latency), "arm,data-latency: three cycle counts, 1 to 8");
#endif

/* Serializes runtime maintenance: a line op issued during a background way op returns SLVERR */
static struct k_spinlock pl310_lock;

static inline void pl310_sync(void)
{
	sys_write32(0, PL310_BASE + PL310_CACHE_SYNC);
	barrier_dsync_fence_full();
}

static inline uint32_t pl310_num_ways(uint32_t aux)
{
	return (aux & PL310_AUX_ASSOCIATIVITY) ? 16U : 8U;
}

static inline uint32_t pl310_way_mask(void)
{
	uint32_t aux = sys_read32(PL310_BASE + PL310_AUX_CTRL);

	return BIT(pl310_num_ways(aux)) - 1U;
}

/* Common tail for a by-way maintenance op: issue, poll to completion, sync. */
static void pl310_by_way(uintptr_t reg)
{
	uint32_t way_mask = pl310_way_mask();

	sys_write32(way_mask, PL310_BASE + reg);
	while ((sys_read32(PL310_BASE + reg) & way_mask) != 0U) {
	}
	pl310_sync();
}

/*
 * Leaves an already-enabled controller untouched: the boot firmware or, under
 * AMP, another core may own it and hold dirty lines in it. This also makes the
 * call a no-op on SMP secondaries, which only run after the boot core has
 * enabled the L2. An enabled controller is used with the configuration it was
 * handed off with; devicetree latencies and straps are not applied.
 */
static void pl310_enable(void)
{
	uint32_t aux;

#if PL310_HAS_TAG_LATENCY
	sys_write32(PL310_LATENCY_REG(DT_INST_PROP_BY_IDX(0, arm_tag_latency, 0),
				      DT_INST_PROP_BY_IDX(0, arm_tag_latency, 1),
				      DT_INST_PROP_BY_IDX(0, arm_tag_latency, 2)),
		    PL310_BASE + PL310_TAG_RAM_CTRL);
#endif
#if PL310_HAS_DATA_LATENCY
	sys_write32(PL310_LATENCY_REG(DT_INST_PROP_BY_IDX(0, arm_data_latency, 0),
				      DT_INST_PROP_BY_IDX(0, arm_data_latency, 1),
				      DT_INST_PROP_BY_IDX(0, arm_data_latency, 2)),
		    PL310_BASE + PL310_DATA_RAM_CTRL);
#endif

	/*
	 * Preserve the reset value of AUX_CTRL (correct way-size and
	 * associativity straps) and only force the shared-override bit when the
	 * platform requests it. On Zynq-7000 this bit is required: without it
	 * the PL310 treats Normal Shareable Cacheable transactions as
	 * non-cacheable and the core hangs at MMU enable.
	 */
	aux = sys_read32(PL310_BASE + PL310_AUX_CTRL);
#if DT_INST_PROP(0, arm_shared_override)
	aux |= PL310_AUX_SHARED_OVERRIDE;
#endif
	sys_write32(aux, PL310_BASE + PL310_AUX_CTRL);

	pl310_by_way(PL310_INV_WAY);

	sys_write32(PL310_INT_ALL, PL310_BASE + PL310_INT_CLEAR);
	sys_write32(PL310_CTRL_ENABLE, PL310_BASE + PL310_CTRL);
	pl310_sync();

	barrier_dsync_fence_full();
	barrier_isync_fence_full();
}

void z_arm_outer_cache_init(void)
{
	if ((sys_read32(PL310_BASE + PL310_CTRL) & PL310_CTRL_ENABLE) != 0U) {
		return;
	}

	pl310_enable();
}

void z_arm_outer_cache_enable(void)
{
	k_spinlock_key_t key = k_spin_lock(&pl310_lock);

	if ((sys_read32(PL310_BASE + PL310_CTRL) & PL310_CTRL_ENABLE) == 0U) {
		pl310_enable();
	}

	k_spin_unlock(&pl310_lock, key);
}

/* Lines from va to the end of its MMU page: one translation covers them */
static inline size_t pl310_chunk_lines(uintptr_t va)
{
#ifdef CONFIG_ARM_AARCH32_MMU
	return (CONFIG_MMU_PAGE_SIZE - (va & (CONFIG_MMU_PAGE_SIZE - 1U))) / PL310_LINE_SIZE;
#else
	ARG_UNUSED(va);
	return SIZE_MAX;
#endif
}

/*
 * PL310_*_LINE_PA registers take a physical address, so each line's VA has to
 * be translated. arch_page_phys_get() walks the page tables under
 * arch_irq_lock(), which makes it far too expensive to call per line: at a
 * 32-byte line and a 4 kB page that would be 128 table walks and 128 irq-lock
 * round trips for every page of a DMA buffer. Translate once per page instead -
 * within a page VA and PA advance together, so the per-line PA is the page's PA
 * plus the same offset.
 */
static inline bool pl310_chunk_pa(uintptr_t va, uintptr_t *pa)
{
#ifdef CONFIG_ARM_AARCH32_MMU
	uintptr_t page = ROUND_DOWN(va, CONFIG_MMU_PAGE_SIZE);
	int rc = arch_page_phys_get((void *)page, pa);

	/*
	 * A buffer handed to cache maintenance is expected to be mapped. If it
	 * is not, there is no correct action left: writing the untranslated VA
	 * would maintain an unrelated physical line, and skipping drops the
	 * line from a flush, leaving dirty data stranded in L2. Skip as the
	 * least-destructive fallback, but assert - this is a caller bug.
	 */
	__ASSERT(rc == 0, "PL310: unmapped VA %p in cache maintenance range", (void *)va);

	if (rc != 0) {
		return false;
	}

	*pa += va - page;

	return true;
#else
	*pa = va;
	return true;
#endif
}

/* Line ops are atomic, the lock only keeps them out of a background way op */
static void pl310_op_pa_range(uintptr_t reg, uintptr_t pa, size_t lines)
{
	k_spinlock_key_t key = k_spin_lock(&pl310_lock);

	for (; lines > 0U; lines--, pa += PL310_LINE_SIZE) {
		sys_write32((uint32_t)pa, PL310_BASE + reg);
	}

	k_spin_unlock(&pl310_lock, key);
}

/* Takes a size, not an end address: a range may end at 4 GiB. Locks per page. */
static void pl310_op_va_range(uintptr_t reg, uintptr_t start, size_t size)
{
	uintptr_t va = ROUND_DOWN(start, PL310_LINE_SIZE);
	size_t lines;

	if (size == 0U) {
		return;
	}

	lines = DIV_ROUND_UP((start - va) + size, PL310_LINE_SIZE);

	/* No switch to by-way ops for large ranges: correct, but slow on big buffers */
	while (lines > 0U) {
		size_t n = MIN(lines, pl310_chunk_lines(va));
		uintptr_t pa;

		if (pl310_chunk_pa(va, &pa)) {
			pl310_op_pa_range(reg, pa, n);
		}

		va += n * PL310_LINE_SIZE;
		lines -= n;
	}
}

static void pl310_locked_sync(void)
{
	k_spinlock_key_t key = k_spin_lock(&pl310_lock);

	pl310_sync();

	k_spin_unlock(&pl310_lock, key);
}

void z_arm_outer_cache_flush_range(void *addr, size_t size)
{
	pl310_op_va_range(PL310_CLEAN_LINE_PA, (uintptr_t)addr, size);
	pl310_locked_sync();
}

/* Partial edge lines are cleaned too, so neighbouring dirty data survives */
void z_arm_outer_cache_invd_range(void *addr, size_t size)
{
	uintptr_t start = (uintptr_t)addr;
	size_t head = start & (PL310_LINE_SIZE - 1U);
	size_t tail;

	if (size == 0U) {
		return;
	}

	if (head != 0U) {
		size_t n = MIN(size, PL310_LINE_SIZE - head);

		pl310_op_va_range(PL310_CLEAN_INV_LINE_PA, start, n);
		start += n;
		size -= n;
	}

	tail = size & (PL310_LINE_SIZE - 1U);
	if (tail != 0U) {
		size -= tail;
		pl310_op_va_range(PL310_CLEAN_INV_LINE_PA, start + size, tail);
	}

	pl310_op_va_range(PL310_INV_LINE_PA, start, size);
	pl310_locked_sync();
}

void z_arm_outer_cache_flush_and_invd_range(void *addr, size_t size)
{
	pl310_op_va_range(PL310_CLEAN_INV_LINE_PA, (uintptr_t)addr, size);
	pl310_locked_sync();
}

void z_arm_outer_cache_flush_all(void)
{
	k_spinlock_key_t key = k_spin_lock(&pl310_lock);

	pl310_by_way(PL310_CLEAN_WAY);

	k_spin_unlock(&pl310_lock, key);
}

void z_arm_outer_cache_flush_and_invd_all(void)
{
	k_spinlock_key_t key = k_spin_lock(&pl310_lock);

	pl310_by_way(PL310_CLEAN_INV_WAY);

	k_spin_unlock(&pl310_lock, key);
}

/* Steps of z_arm_outer_cache_dcache_disable(), joined into one asm statement */
#define PL310_ASM_SCTLR_C_OFF                                                                      \
	"mrc	p15, 0, %[tmp], c1, c0, 0\n"                                                          \
	"bic	%[tmp], %[tmp], #4\n"                                                                 \
	"mcr	p15, 0, %[tmp], c1, c0, 0\n"                                                          \
	"isb\n"

#define PL310_ASM_L1_CLEAN_INV_ALL                                                                 \
	"mov	%[tmp], #0\n"                                                                         \
	"mcr	p15, 2, %[tmp], c0, c0, 0\n"                                                          \
	"isb\n"                                                                                    \
	"mrc	p15, 1, %[ccsidr], c0, c0, 0\n"                                                       \
	"and	%[line_shift], %[ccsidr], #7\n"                                                       \
	"add	%[line_shift], %[line_shift], #4\n"                                                   \
	"ubfx	%[way], %[ccsidr], #3, #10\n"                                                        \
	"clz	%[way_shift], %[way]\n"                                                               \
	"ubfx	%[set], %[ccsidr], #13, #15\n"                                                       \
	"1:\n"                                                                                     \
	"ubfx	%[way], %[ccsidr], #3, #10\n"                                                        \
	"2:\n"                                                                                     \
	"lsl	%[sw], %[way], %[way_shift]\n"                                                        \
	"lsl	%[tmp], %[set], %[line_shift]\n"                                                      \
	"orr	%[sw], %[sw], %[tmp]\n"                                                               \
	"mcr	p15, 0, %[sw], c7, c14, 2\n"                                                          \
	"subs	%[way], %[way], #1\n"                                                                \
	"bge	2b\n"                                                                                 \
	"subs	%[set], %[set], #1\n"                                                                \
	"bge	1b\n"                                                                                 \
	"dsb\n"

#define PL310_ASM_L2_CLEAN_INV_OFF                                                                 \
	"str	%[way_mask], [%[base], #%c[cinv_way]]\n"                                              \
	"3:\n"                                                                                     \
	"ldr	%[tmp], [%[base], #%c[cinv_way]]\n"                                                   \
	"tst	%[tmp], %[way_mask]\n"                                                                \
	"bne	3b\n"                                                                                 \
	"mov	%[tmp], #0\n"                                                                         \
	"str	%[tmp], [%[base], #%c[sync]]\n"                                                       \
	"str	%[tmp], [%[base], #%c[ctrl]]\n"                                                       \
	"dsb\n"

/*
 * C=0 reads bypass L2: no memory access until L1 and L2 are clean, so the steps
 * share one asm statement and no compiler spill can land between them. The L2
 * is then turned off, as non-cacheable exclusives never succeed through it on
 * Zynq-7000. Not SMP/AMP-safe.
 */
void z_arm_outer_cache_dcache_disable(void)
{
	uintptr_t base = PL310_BASE;
	uint32_t way_mask = pl310_way_mask();
	uint32_t ccsidr, line_shift, way_shift, set, way, sw, tmp;
	unsigned int key;

	__ASSERT(arch_num_cpus() == 1, "PL310: D-cache disable is single-CPU only");
	key = arch_irq_lock();

	__asm__ volatile(
		PL310_ASM_SCTLR_C_OFF PL310_ASM_L1_CLEAN_INV_ALL PL310_ASM_L2_CLEAN_INV_OFF
		: [ccsidr] "=&r"(ccsidr), [line_shift] "=&r"(line_shift),
		  [way_shift] "=&r"(way_shift), [set] "=&r"(set), [way] "=&r"(way), [sw] "=&r"(sw),
		  [tmp] "=&r"(tmp)
		: [base] "r"(base), [way_mask] "r"(way_mask), [cinv_way] "i"(PL310_CLEAN_INV_WAY),
		  [sync] "i"(PL310_CACHE_SYNC), [ctrl] "i"(PL310_CTRL)
		: "cc", "memory");

	arch_irq_unlock(key);
}
