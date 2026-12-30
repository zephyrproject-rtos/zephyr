/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Stage 2 translation: 39-bit guest physical addresses, 4 KiB granule, walks
 * starting at level 1. Mappings use 2 MiB blocks where the alignment allows it,
 * and pages elsewhere.
 */

#include <errno.h>
#include <limits.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/minmax.h>

#include "zvisor_priv.h"

#define L1_SHIFT	30
#define L2_SHIFT	21
#define L3_SHIFT	12

#define PAGE		BIT64(L3_SHIFT)

#define DESC_BLOCK	BIT64(0)
#define DESC_TABLE	(BIT64(0) | BIT64(1))
#define DESC_PAGE	(BIT64(0) | BIT64(1))
#define DESC_ADDR	GENMASK64(47, 12)
#define DESC_NORMAL_WB	(0xfULL << 2)
#define DESC_DEVICE	(0x1ULL << 2)	/* nGnRE */
#define DESC_RW		(0x3ULL << 6)
#define DESC_SH_INNER	(0x3ULL << 8)
#define DESC_AF		BIT64(10)
#define DESC_XN		BIT64(54)

#define ATTR_RAM	(DESC_NORMAL_WB | DESC_SH_INNER | DESC_RW | DESC_AF)
#define ATTR_RAM_NOEXEC	(ATTR_RAM | DESC_XN)
#define ATTR_DEVICE	(DESC_DEVICE | DESC_XN | DESC_RW | DESC_AF)

#define VTCR_T0SZ	(64U - ARM64_STAGE2_IPA_BITS)
#define VTCR_SL0_L1	BIT64(6)
#define VTCR_WALK_WB	(BIT64(8) | BIT64(10) | (0x3ULL << 12))	/* inner shareable */
#define VTCR_PS_SHIFT	16
#define VTCR_RES1	BIT64(31)

#define VTTBR_VMID_SHIFT 48

/* Get the next-level table of an entry, or NULL on table exhaustion or block conflict */
static uint64_t *next_table(struct arm64_stage2 *stage2, uint64_t *entry, int *err)
{
	if (*entry == 0U) {
		if (stage2->num_tables >= stage2->max_tables) {
			*err = -ENOMEM;
			return NULL;
		}
		*entry = k_mem_phys_addr(stage2->tables[stage2->num_tables]) | DESC_TABLE;
		stage2->num_tables++;
	} else {
		if ((*entry & DESC_TABLE) != DESC_TABLE) {
			*err = -EINVAL;
			return NULL;
		}
	}

	return k_mem_virt_addr(*entry & DESC_ADDR);
}

bool arm64_stage2_cpu_probe(uint8_t *hpa_bits)
{
	static const uint8_t parange_bits[] = {32U, 36U, 40U, 42U, 44U, 48U};
	uint64_t mmfr0 = read_id_aa64mmfr0_el1();
	uint32_t parange = min((uint32_t)(mmfr0 & 0xfU), (uint32_t)ARRAY_SIZE(parange_bits) - 1U);
	uint32_t tgran4 = (uint32_t)((mmfr0 >> 28) & 0xfU);
	uint32_t tgran4_2 = (uint32_t)((mmfr0 >> 40) & 0xfU);
	bool gran4_ok = tgran4_2 != 1U && (tgran4_2 != 0U || tgran4 != 0xfU);

	*hpa_bits = min(parange_bits[parange], (uint8_t)CONFIG_ARM64_PA_BITS);

	return gran4_ok;
}

static int stage2_attr_get(enum arm64_stage2_type type, uint64_t *attr)
{
	switch (type) {
	case ARM64_STAGE2_RAM:
		*attr = ATTR_RAM;
		return 0;
	case ARM64_STAGE2_RAM_NOEXEC:
		*attr = ATTR_RAM_NOEXEC;
		return 0;
	case ARM64_STAGE2_DEVICE:
		*attr = ATTR_DEVICE;
		return 0;
	default:
		return -EINVAL;
	}
}

int arm64_stage2_map(struct arm64_stage2 *stage2, uint64_t gpa, uint64_t hpa, size_t size,
		     enum arm64_stage2_type type)
{
	uint64_t attr;
	uint64_t end = gpa + size;
	int err = stage2_attr_get(type, &attr);

	if (err != 0) {
		return err;
	}

	while (gpa < end) {
		uint64_t *l2;
		uint64_t *entry;
		size_t step = ARM64_STAGE2_BLOCK;

		err = 0;
		l2 = next_table(stage2, &stage2->tables[0][gpa >> L1_SHIFT], &err);

		if (l2 == NULL) {
			return err;
		}

		entry = &l2[(gpa >> L2_SHIFT) % 512U];
		if (IS_ALIGNED(gpa | hpa, ARM64_STAGE2_BLOCK) && end - gpa >= step) {
			if (*entry != 0U) {
				return -EINVAL;
			}
			*entry = hpa | attr | DESC_BLOCK;
		} else {
			uint64_t *l3 = next_table(stage2, entry, &err);
			uint64_t *leaf;

			if (l3 == NULL) {
				return err;
			}
			step = PAGE;
			leaf = &l3[(gpa >> L3_SHIFT) % 512U];
			if (*leaf != 0U) {
				return -EINVAL;
			}
			*leaf = hpa | attr | DESC_PAGE;
		}

		gpa += step;
		hpa += step;
	}

	barrier_dsync_fence_full();

	return 0;
}

void arm64_stage2_activate(const struct arm64_stage2 *stage2)
{
	/* At most 48 bits of output address, the limit of the 4 KiB granule */
	uint64_t parange = min(read_id_aa64mmfr0_el1() & 0xfU, 5U);

	write_sysreg(VTCR_RES1 | (parange << VTCR_PS_SHIFT) | VTCR_WALK_WB | VTCR_SL0_L1 |
			     VTCR_T0SZ,
		     vtcr_el2);
	write_sysreg(k_mem_phys_addr(stage2->tables) |
			     ((uint64_t)stage2->vmid << VTTBR_VMID_SHIFT),
		     vttbr_el2);
	barrier_isync_fence_full();

	/* Drop what an earlier use of the VMID left in this CPU */
	__asm__ volatile("tlbi vmalls12e1; ic iallu; dsb nsh; isb" : : : "memory");
}
