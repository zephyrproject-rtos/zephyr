/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>

#include "soc_gsc.h"

/*
 * The GSC_LOCK_COMMIT_* constants follow the register field names. These aliases follow the
 * devicetree group names ("ppc", "spc", ...) so a name token can be pasted onto GSC_GROUP_.
 */
#define GSC_GROUP_ATTRIBVIOL	GSC_LOCK_COMMIT_ATTRIBVIOL_CONFIG
#define GSC_GROUP_PPC		GSC_LOCK_COMMIT_PPC_AATRIB
#define GSC_GROUP_SPC		GSC_LOCK_COMMIT_SPC_AATRIB
#define GSC_GROUP_FPPC		GSC_LOCK_COMMIT_FPPC_AATRIB
#define GSC_GROUP_VTOR		GSC_LOCK_COMMIT_VTOR

/* Helpers to get name tokens from device tree node */
#define GSC_PPC_NAME(node, prop, idx)	UTIL_CAT(GSC_PPC_,					\
						 DT_STRING_UPPER_TOKEN_BY_IDX(node, prop, idx))
#define GSC_BLOCK_NAME(node, prop, idx)	UTIL_CAT(GSC_SUB_BLOCK_,				\
						 DT_STRING_UPPER_TOKEN_BY_IDX(node, prop, idx))
#define GSC_GROUP_NAME(node, prop, idx)	UTIL_CAT(GSC_GROUP_,					\
						 DT_STRING_UPPER_TOKEN_BY_IDX(node, prop, idx))

/*
 * Lock and commit use one bit per group in a single register. OR together the groups listed in
 * a string-array property, or evaluate to 0 when the property is absent.
 */
#define GSC_GROUPS(prop)									\
	(COND_CODE_1(DT_NODE_HAS_PROP(GSC_NODE, prop),						\
		    (DT_FOREACH_PROP_ELEM_SEP(GSC_NODE, prop, GSC_GROUP_NAME, (|))), (0)))

/*
 * A range property is a flat list of <offset size> pairs, so an element index is either an offset
 * (even) or the size that follows it (odd).
 */
#define GSC_IS_SIZE_ELEM(idx)		((idx) % 2 == 1)

/* Size paired with the offset at idx, or 0 when the list ends right after the offset */
#define GSC_RANGE_SIZE(node, prop, idx)								\
	COND_CODE_1(DT_PROP_HAS_IDX(node, prop, UTIL_INC(idx)),					\
		    (DT_PROP_BY_IDX(node, prop, UTIL_INC(idx))), (0))

#define GSC_RANGE_LAST_BYTE(off, sz)	((off) + (sz) - 1)

#define GSC_FLASH_BANK_OF(off)		((off) / GSC_FLASH_BANK_SIZE)
#define GSC_FLASH_SECTOR_OF(off)	(((off) % GSC_FLASH_BANK_SIZE) / GSC_FLASH_SECTOR_SIZE)

/* Checks that apply to every flash range */
#define GSC_ASSERT_FLASH_RANGE_VALID(skip, off, sz)						\
	BUILD_ASSERT((skip) || ((sz) > 0 && (off) % GSC_FLASH_SECTOR_SIZE == 0 &&		\
				(sz) % GSC_FLASH_SECTOR_SIZE == 0),				\
		     "GSC: flash range must be a non-empty multiple of the 2 KB sector size");	\
	BUILD_ASSERT((skip) ||									\
		     GSC_FLASH_BANK_OF(GSC_RANGE_LAST_BYTE(off, sz)) <= GSC_MAIN_FLASH_BANK_1,	\
		     "GSC: flash range is outside the two main flash banks");			\
	BUILD_ASSERT((skip) || GSC_FLASH_BANK_OF(off) ==					\
		     GSC_FLASH_BANK_OF(GSC_RANGE_LAST_BYTE(off, sz)),				\
		     "GSC: flash range crosses a flash bank boundary")

/*
 * For sectors 32 and above, one hardware bit covers 8 sectors. Protecting a few extra sectors is
 * harmless, but clearing the privileged-only attribute of a whole group would open more flash to
 * unprivileged code than the range lists, so those ranges must start and end on group boundaries.
 */
#define GSC_ASSERT_FLASH_RANGE_GROUP_ALIGNED(skip, off, sz)					\
	BUILD_ASSERT((skip) ||									\
		     ((GSC_FLASH_SECTOR_OF(off) < GSC_FLASH_PRIVATTRIBA_MAX_SECTORS ||		\
		       GSC_FLASH_SECTOR_OF(off) % GSC_FLASH_PRIVATTRIBB_SECTORS_PER_BIT == 0) &&\
		      (GSC_FLASH_SECTOR_OF(GSC_RANGE_LAST_BYTE(off, sz)) <			\
		       GSC_FLASH_PRIVATTRIBA_MAX_SECTORS ||					\
		       (GSC_FLASH_SECTOR_OF(GSC_RANGE_LAST_BYTE(off, sz)) + 1) %		\
		       GSC_FLASH_PRIVATTRIBB_SECTORS_PER_BIT == 0)),				\
		     "GSC: unprivileged flash range must start and end on 8-sector boundaries "	\
		     "above sector 31")

#define GSC_CHECK_FLASH_RANGE(node, prop, idx)							\
	GSC_ASSERT_FLASH_RANGE_VALID(GSC_IS_SIZE_ELEM(idx),					\
				     DT_PROP_BY_IDX(node, prop, idx),				\
				     GSC_RANGE_SIZE(node, prop, idx));

#define GSC_CHECK_FLASH_RANGE_GROUP_ALIGNED(node, prop, idx)					\
	GSC_CHECK_FLASH_RANGE(node, prop, idx)							\
	GSC_ASSERT_FLASH_RANGE_GROUP_ALIGNED(GSC_IS_SIZE_ELEM(idx),				\
					     DT_PROP_BY_IDX(node, prop, idx),			\
					     GSC_RANGE_SIZE(node, prop, idx));

#define GSC_IS_SRAM_CHUNK_BOUNDARY(x)								\
	((x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK0_512B ||				\
	 (x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK1_512B ||				\
	 (x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK2_1KB ||				\
	 (x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK3_2KB ||				\
	 (x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK4_4KB ||				\
	 (x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK5_4KB ||				\
	 (x) % GSC_SPC_SRAM_PAGE_SIZE == GSC_SPC_SRAM_CHUNK6_4KB)

#define GSC_ASSERT_SRAM_RANGE_VALID(skip, off, sz)						\
	BUILD_ASSERT((skip) || ((sz) > 0 && (off) + (sz) <= GSC_SRAM_SIZE),			\
		     "GSC: SRAM range must be non-empty and inside the SRAM");			\
	BUILD_ASSERT((skip) || (GSC_IS_SRAM_CHUNK_BOUNDARY(off) &&				\
				GSC_IS_SRAM_CHUNK_BOUNDARY((off) + (sz))),			\
		     "GSC: SRAM range must start and end on SRAM protection chunk boundaries")

#define GSC_CHECK_SRAM_RANGE(node, prop, idx)							\
	GSC_ASSERT_SRAM_RANGE_VALID(GSC_IS_SIZE_ELEM(idx), DT_PROP_BY_IDX(node, prop, idx),	\
				    GSC_RANGE_SIZE(node, prop, idx));

BUILD_ASSERT((GSC_GROUPS(ti_commit_groups) & ~GSC_GROUPS(ti_lock_groups)) == 0,
	     "ti,commit-groups must also be listed in ti,lock-groups");

/* Convert a byte range inside one flash bank to its bank and sector numbers */
static void __maybe_unused gsc_flash_sectors(uint32_t offset, uint32_t size,
					     enum gsc_flash_region *bank, uint32_t *first,
					     uint32_t *last)
{
	*bank = (enum gsc_flash_region)GSC_FLASH_BANK_OF(offset);
	*first = GSC_FLASH_SECTOR_OF(offset);
	*last = GSC_FLASH_SECTOR_OF(GSC_RANGE_LAST_BYTE(offset, size));
}

/* Call fn for every sector of every <offset size> pair, stopping at the first error */
static int __maybe_unused gsc_for_each_flash_sector(const uint32_t *ranges, size_t len,
						    int (*fn)(enum gsc_flash_region bank,
							      uint32_t sector))
{
	for (size_t i = 0; i < len; i += 2) {
		enum gsc_flash_region bank;
		uint32_t first;
		uint32_t last;

		gsc_flash_sectors(ranges[i], ranges[i + 1], &bank, &first, &last);

		for (uint32_t sector = first; sector <= last; sector++) {
			int ret = fn(bank, sector);

			if (ret != 0) {
				return ret;
			}
		}
	}

	return 0;
}

/* True if an earlier boot stage already committed this group, so its registers are frozen */
static bool __maybe_unused gsc_frozen(uint32_t group)
{
	return (gsc_get_commit() & group) != 0;
}

#if DT_NODE_HAS_PROP(GSC_NODE, ti_privilege_context_protect)
static int gsc_apply_privilege_context_protect(void)
{
	static const enum gsc_sub_block blocks[] = {
		DT_FOREACH_PROP_ELEM_SEP(GSC_NODE,
					 ti_privilege_context_protect,
					 GSC_BLOCK_NAME,
					 (,))
	};

	for (size_t i = 0; i < ARRAY_SIZE(blocks); i++) {
		int ret = gsc_privilege_context_protect(blocks[i]);

		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_unprivileged_flash_ranges)
BUILD_ASSERT(DT_PROP_LEN(GSC_NODE, ti_unprivileged_flash_ranges) % 2 == 0,
	     "ti,unprivileged-flash-ranges must be a list of <offset size> pairs");
DT_FOREACH_PROP_ELEM(GSC_NODE, ti_unprivileged_flash_ranges,
		     GSC_CHECK_FLASH_RANGE_GROUP_ALIGNED)

static int gsc_flash_make_unprivileged(enum gsc_flash_region bank, uint32_t sector)
{
	return gsc_flash_privilege_access(bank, sector, false);
}

static int gsc_apply_unprivileged_flash(void)
{
	static const uint32_t ranges[] = DT_PROP(GSC_NODE, ti_unprivileged_flash_ranges);

	return gsc_for_each_flash_sector(ranges, ARRAY_SIZE(ranges), gsc_flash_make_unprivileged);
}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_unprivileged_sram_ranges)
BUILD_ASSERT(DT_PROP_LEN(GSC_NODE, ti_unprivileged_sram_ranges) % 2 == 0,
	     "ti,unprivileged-sram-ranges must be a list of <offset size> pairs");
DT_FOREACH_PROP_ELEM(GSC_NODE, ti_unprivileged_sram_ranges, GSC_CHECK_SRAM_RANGE)

/* Length of the SRAM protection chunk that starts exactly at @p offset */
static uint32_t gsc_sram_chunk_len(uint32_t offset)
{
	static const uint16_t chunk_start[] = {
		GSC_SPC_SRAM_CHUNK0_512B,
		GSC_SPC_SRAM_CHUNK1_512B,
		GSC_SPC_SRAM_CHUNK2_1KB,
		GSC_SPC_SRAM_CHUNK3_2KB,
		GSC_SPC_SRAM_CHUNK4_4KB,
		GSC_SPC_SRAM_CHUNK5_4KB,
		GSC_SPC_SRAM_CHUNK6_4KB,
	};
	const uint32_t in_page = offset % GSC_SPC_SRAM_PAGE_SIZE;
	uint32_t len = 0;

	for (size_t i = 0; i < ARRAY_SIZE(chunk_start); i++) {
		if (in_page == chunk_start[i]) {
			len = ((i + 1 < ARRAY_SIZE(chunk_start)) ?
			       chunk_start[i + 1] : GSC_SPC_SRAM_PAGE_SIZE) - chunk_start[i];
		}
	}

	return len;
}

static int gsc_apply_unprivileged_sram(void)
{
	static const uint32_t ranges[] = DT_PROP(GSC_NODE, ti_unprivileged_sram_ranges);
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(ranges); i += 2) {
		const uint32_t end = ranges[i] + ranges[i + 1];

		for (uint32_t offset = ranges[i];
		     offset < end;
		     offset += gsc_sram_chunk_len(offset)) {
			ret = gsc_sram_privilege_access(offset, false);

			if (ret != 0) {
				return ret;
			}
		}
	}

	return 0;
}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_privileged_peripherals)
static int gsc_apply_privileged_peripherals(void)
{
	static const uint32_t ids[] = {
		DT_FOREACH_PROP_ELEM_SEP(GSC_NODE, ti_privileged_peripherals, GSC_PPC_NAME, (,))
	};

	for (size_t i = 0; i < ARRAY_SIZE(ids); i++) {
		int ret = gsc_ppc_privilege_access(ids[i], true);

		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_write_protect_ranges)
BUILD_ASSERT(DT_PROP_LEN(GSC_NODE, ti_write_protect_ranges) % 2 == 0,
	     "ti,write-protect-ranges must be a list of <offset size> pairs");
DT_FOREACH_PROP_ELEM(GSC_NODE, ti_write_protect_ranges, GSC_CHECK_FLASH_RANGE)

static int gsc_apply_write_protect(void)
{
	static const uint32_t ranges[] = DT_PROP(GSC_NODE, ti_write_protect_ranges);

	return gsc_for_each_flash_sector(ranges, ARRAY_SIZE(ranges), gsc_flash_write_protect);
}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_hide_ranges)
BUILD_ASSERT(DT_PROP_LEN(GSC_NODE, ti_hide_ranges) % 2 == 0,
	     "ti,hide-ranges must be a list of <offset size> pairs");
DT_FOREACH_PROP_ELEM(GSC_NODE, ti_hide_ranges, GSC_CHECK_FLASH_RANGE)

/* Each bank has a single hide range */
#define GSC_HIDE_IN_BANK(node, prop, idx, bank)							\
	+ (!GSC_IS_SIZE_ELEM(idx) && GSC_FLASH_BANK_OF(DT_PROP_BY_IDX(node, prop, idx)) == (bank))
#define GSC_HIDE_BANK_COUNT(bank)								\
	(0 DT_FOREACH_PROP_ELEM_VARGS(GSC_NODE, ti_hide_ranges, GSC_HIDE_IN_BANK, bank))

BUILD_ASSERT(GSC_HIDE_BANK_COUNT(GSC_MAIN_FLASH_BANK_0) <= 1 &&
	     GSC_HIDE_BANK_COUNT(GSC_MAIN_FLASH_BANK_1) <= 1,
	     "ti,hide-ranges allows at most one range per flash bank");

#ifdef CONFIG_SOC_GSC_HIDE
static int gsc_apply_hide(void)
{
	static const uint32_t ranges[] = DT_PROP(GSC_NODE, ti_hide_ranges);

	for (size_t i = 0; i < ARRAY_SIZE(ranges); i += 2) {
		enum gsc_flash_region bank;
		uint32_t first;
		uint32_t last;
		int ret;

		gsc_flash_sectors(ranges[i], ranges[i + 1], &bank, &first, &last);

		ret = gsc_flash_hide_protect(bank, first, last);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}
#endif /* CONFIG_SOC_GSC_HIDE */
#endif

/*
 * Groups committed by an earlier boot stage stay frozen across any reset other than BOOTRST, so
 * their registers are not written again. The hardware would ignore those writes anyway.
 */
int gsc_policy_apply(void)
{
	const uint32_t committed __maybe_unused = gsc_get_commit();
	int ret = 0;

#if DT_NODE_HAS_PROP(GSC_NODE, ti_privilege_context_protect)
	if (!gsc_frozen(GSC_LOCK_COMMIT_ATTRIBVIOL_CONFIG)) {
		ret = gsc_apply_privilege_context_protect();
	}

	if (ret < 0) {
		return ret;
	}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_unprivileged_flash_ranges)
	if (!gsc_frozen(GSC_LOCK_COMMIT_FPPC_AATRIB)) {
		ret = gsc_apply_unprivileged_flash();
	}

	if (ret < 0) {
		return ret;
	}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_unprivileged_sram_ranges)
	if (!gsc_frozen(GSC_LOCK_COMMIT_SPC_AATRIB)) {
		ret = gsc_apply_unprivileged_sram();
	}

	if (ret < 0) {
		return ret;
	}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_privileged_peripherals)
	if (!gsc_frozen(GSC_LOCK_COMMIT_PPC_AATRIB)) {
		ret = gsc_apply_privileged_peripherals();
	}

	if (ret < 0) {
		return ret;
	}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_write_protect_ranges)
	ret = gsc_apply_write_protect();

	if (ret < 0) {
		return ret;
	}
#endif

/* Hide is irreversible until BOOTRST */
#if defined(CONFIG_SOC_GSC_HIDE) && DT_NODE_HAS_PROP(GSC_NODE, ti_hide_ranges)
	ret = gsc_apply_hide();

	if (ret < 0) {
		return ret;
	}
#endif

#if defined(CONFIG_SOC_GSC_HIDE) && DT_PROP(GSC_NODE, ti_hide_enable)
	ret = gsc_flash_hide_protect_enable();

	if (ret < 0) {
		return ret;
	}
#endif

#if DT_NODE_HAS_PROP(GSC_NODE, ti_vtor_ns)
	if (!gsc_frozen(GSC_LOCK_COMMIT_VTOR)) {
		ret = gsc_set_vtor_ns(DT_PROP(GSC_NODE, ti_vtor_ns));
	}

	if (ret < 0) {
		return ret;
	}
#endif

#ifdef CONFIG_SOC_GSC_LOCK
	if ((GSC_GROUPS(ti_lock_groups) & ~committed) != 0) {
		ret = gsc_lock_registers(GSC_GROUPS(ti_lock_groups) & ~committed);
	}

	if (ret < 0) {
		return ret;
	}
#endif

/* Commit is irreversible until BOOTRST */
#ifdef CONFIG_SOC_GSC_COMMIT
	if ((GSC_GROUPS(ti_commit_groups) & ~committed) != 0) {
		ret = gsc_commit_registers(GSC_GROUPS(ti_commit_groups) & ~committed);
	}
#endif

	return ret;
}
