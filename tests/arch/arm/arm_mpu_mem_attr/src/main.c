/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <cmsis_core.h>

#include <zephyr/arch/arm/mpu/arm_mpu.h>
#include <zephyr/devicetree.h>
#include <zephyr/ztest.h>

/* Expected MPU encoding of a devicetree region. */
struct expected_region {
	uint32_t addr;
	uint32_t access;
	bool executable;
	bool shareable;
	bool cacheable;
};

#define EXPECTED_REGION(label, _access, _executable, _shareable, _cacheable)                       \
	{                                                                                          \
		.addr = DT_REG_ADDR(DT_NODELABEL(label)),                                          \
		.access = (_access),                                                               \
		.executable = (_executable),                                                       \
		.shareable = (_shareable),                                                         \
		.cacheable = (_cacheable),                                                         \
	}

static const struct expected_region expected_regions[] = {
	EXPECTED_REGION(test_mpu_region, P_RO_U_NA_Msk, false, false, false),
	EXPECTED_REGION(policy_rw_shared, P_RW_U_RW_Msk, false, true, false),
	EXPECTED_REGION(policy_rx_user, P_RO_U_RO_Msk, true, false, true),
#if defined(CONFIG_ARMV7_R)
	EXPECTED_REGION(policy_rw_user_ro, P_RW_U_RO_Msk, false, false, true),
#endif
	/* Without the explicit marker, the ARM type controls permissions. */
	EXPECTED_REGION(legacy_mpu_region, P_RW_U_NA_Msk, false, false, false),
};

static inline uint32_t read_mpu_info(void)
{
	uint32_t value;

	__get_CP(15, 0, value, 0, 0, 4);
	return value;
}

#if defined(CONFIG_ARMV7_R)
static inline uint32_t region_count(void)
{
	return (read_mpu_info() & MPU_TYPE_DREGION_Msk) >> MPU_TYPE_DREGION_Pos;
}

static inline void select_region(uint32_t index)
{
	__set_CP(15, 0, index, 6, 2, 0);
}

static inline uint32_t read_region_base(void)
{
	uint32_t value;

	__get_CP(15, 0, value, 6, 1, 0);
	return value & MPU_RBAR_ADDR_Msk;
}

static inline uint32_t read_region_attributes(void)
{
	uint32_t value;

	__get_CP(15, 0, value, 6, 1, 4);
	return value;
}

static const arm_mpu_region_attr_t ram_rw = REGION_RAM_XN_ATTR(REGION_4K);
static const arm_mpu_region_attr_t ram_ro = REGION_RAM_PRIV_RO_XN_ATTR(REGION_4K);
static const arm_mpu_region_attr_t ram_text = REGION_RAM_PRIV_RX_ATTR(REGION_4K);
static const arm_mpu_region_attr_t ram_rwx = REGION_RAM_PRIV_RWX_ATTR(REGION_4K);
static const arm_mpu_region_attr_t shared =
	REGION_RAM_NOCACHE_SHAREABLE_P_RW_U_RW_XN_ATTR(REGION_4K);

ZTEST(arm_mpu_mem_attr, test_region_attributes)
{
	zassert_equal(ram_rw.rasr & MPU_RASR_AP_Msk, P_RW_U_NA_Msk);
	zassert_true((ram_rw.rasr & NOT_EXEC) != 0U);
	zassert_equal(ram_ro.rasr & MPU_RASR_AP_Msk, P_RO_U_NA_Msk);
	zassert_true((ram_ro.rasr & NOT_EXEC) != 0U);
	zassert_equal(ram_text.rasr & MPU_RASR_AP_Msk, P_RO_U_NA_Msk);
	zassert_true((ram_text.rasr & NOT_EXEC) == 0U);
	zassert_equal(ram_rwx.rasr & MPU_RASR_AP_Msk, P_RW_U_NA_Msk);
	zassert_true((ram_rwx.rasr & NOT_EXEC) == 0U);
	zassert_equal(shared.rasr, NORMAL_OUTER_INNER_NON_CACHEABLE_SHAREABLE | NOT_EXEC |
					   REGION_4K | P_RW_U_RW_Msk);
}

static void check_region(uint32_t index, const struct expected_region *expected)
{
	uint32_t attributes;
	uint32_t memory;

	select_region(index);
	attributes = read_region_attributes();

	if (expected->cacheable) {
		memory = expected->shareable
				 ? NORMAL_OUTER_INNER_WRITE_BACK_WRITE_READ_ALLOCATE_SHAREABLE
				 : NORMAL_OUTER_INNER_WRITE_BACK_WRITE_READ_ALLOCATE_NON_SHAREABLE;
	} else {
		memory = expected->shareable ? NORMAL_OUTER_INNER_NON_CACHEABLE_SHAREABLE
					     : NORMAL_OUTER_INNER_NON_CACHEABLE_NON_SHAREABLE;
	}

	zassert_equal(attributes & MPU_RASR_AP_Msk, expected->access,
		      "region 0x%x has wrong access", expected->addr);
	zassert_equal((attributes & NOT_EXEC) == 0U, expected->executable,
		      "region 0x%x has wrong execute-never", expected->addr);

	/* Legacy ARMv7-R DT regions fold the encoded region size into the
	 * attribute value, so only access and execute-never are checked.
	 */
	if (expected->addr == DT_REG_ADDR(DT_NODELABEL(legacy_mpu_region))) {
		return;
	}

	zassert_equal(attributes &
			      (MPU_RASR_TEX_Msk | MPU_RASR_C_Msk | MPU_RASR_B_Msk | MPU_RASR_S_Msk),
		      memory, "region 0x%x has wrong memory type", expected->addr);
}
#elif defined(CONFIG_AARCH32_ARMV8_R)
static inline uint32_t region_count(void)
{
	return (read_mpu_info() >> MPU_IR_REGION_Pos) & MPU_IR_REGION_Msk;
}

static inline void select_region(uint32_t index)
{
	__set_CP(15, 0, index, 6, 2, 1);
}

static inline uint32_t read_rbar(void)
{
	uint32_t value;

	__get_CP(15, 0, value, 6, 3, 0);
	return value;
}

static inline uint32_t read_region_base(void)
{
	return read_rbar() & MPU_RBAR_BASE_Msk;
}

static inline uint32_t read_rlar(void)
{
	uint32_t value;

	__get_CP(15, 0, value, 6, 3, 1);
	return value;
}

static inline uint32_t read_region_limit(void)
{
	return read_rlar() | ~MPU_RLAR_LIMIT_Msk;
}

static const arm_mpu_region_attr_t ram_rw = REGION_RAM_ATTR(0x1000);
static const arm_mpu_region_attr_t ram_ro = REGION_RAM_PRIV_RO_XN_ATTR(0x1000);
static const arm_mpu_region_attr_t ram_text = REGION_RAM_PRIV_RX_ATTR(0x1000);
static const arm_mpu_region_attr_t ram_rwx = REGION_RAM_PRIV_RWX_ATTR(0x1000);
static const arm_mpu_region_attr_t shared =
	REGION_RAM_NOCACHE_OUTER_SHAREABLE_P_RW_U_RW_XN_ATTR(0x1000);

ZTEST(arm_mpu_mem_attr, test_region_attributes)
{
	zassert_equal(ram_rw.rbar & MPU_RBAR_AP_Msk, P_RW_U_NA_Msk);
	zassert_true((ram_rw.rbar & NOT_EXEC) != 0U);
	zassert_equal(ram_ro.rbar & MPU_RBAR_AP_Msk, P_RO_U_NA_Msk);
	zassert_true((ram_ro.rbar & NOT_EXEC) != 0U);
	zassert_equal(ram_text.rbar & MPU_RBAR_AP_Msk, P_RO_U_NA_Msk);
	zassert_true((ram_text.rbar & NOT_EXEC) == 0U);
	zassert_equal(ram_rwx.rbar & MPU_RBAR_AP_Msk, P_RW_U_NA_Msk);
	zassert_true((ram_rwx.rbar & NOT_EXEC) == 0U);
	zassert_equal(shared.rbar & MPU_RBAR_AP_Msk, P_RW_U_RW_Msk);
	zassert_true((shared.rbar & NOT_EXEC) != 0U);
	zassert_equal(shared.rbar & MPU_RBAR_SH_Msk, OUTER_SHAREABLE_Msk);
	zassert_equal(shared.mair_idx, MPU_MAIR_INDEX_SRAM_NOCACHE);
}

static void check_region(uint32_t index, const struct expected_region *expected)
{
	uint32_t rbar;
	uint32_t rlar;

	select_region(index);
	rbar = read_rbar();
	rlar = read_rlar();

	zassert_equal(rbar & MPU_RBAR_AP_Msk, expected->access, "region 0x%x has wrong access",
		      expected->addr);
	zassert_equal((rbar & NOT_EXEC) == 0U, expected->executable,
		      "region 0x%x has wrong execute-never", expected->addr);
	zassert_equal(rbar & MPU_RBAR_SH_Msk,
		      expected->shareable ? OUTER_SHAREABLE_Msk : NON_SHAREABLE_Msk,
		      "region 0x%x has wrong shareability", expected->addr);
	zassert_equal((rlar & MPU_RLAR_AttrIndx_Msk) >> MPU_RLAR_AttrIndx_Pos,
		      expected->cacheable ? MPU_MAIR_INDEX_SRAM : MPU_MAIR_INDEX_SRAM_NOCACHE,
		      "region 0x%x has wrong memory type", expected->addr);
}

/* PMSAv8 does not resolve overlapping enabled regions by priority. */
ZTEST(arm_mpu_mem_attr, test_no_overlapping_regions)
{
	uint32_t count = region_count();

	for (uint32_t index = 0U; index < count; index++) {
		uint32_t base;
		uint32_t limit;

		select_region(index);
		if ((read_rlar() & MPU_RLAR_EN_Msk) == 0U) {
			continue;
		}
		base = read_region_base();
		limit = read_region_limit();

		for (uint32_t other = 0U; other < index; other++) {
			select_region(other);
			if ((read_rlar() & MPU_RLAR_EN_Msk) == 0U) {
				continue;
			}
			zassert_false((base <= read_region_limit()) &&
					      (read_region_base() <= limit),
				      "MPU regions %u and %u overlap", index, other);
		}
	}
}
#else
#error "This test requires ARMv7-R or ARMv8-R"
#endif

/* Check the MPU state programmed at boot from the devicetree regions. */
ZTEST(arm_mpu_mem_attr, test_dt_regions_programmed)
{
	uint32_t count = region_count();

	for (size_t i = 0U; i < ARRAY_SIZE(expected_regions); i++) {
		uint32_t index;

		for (index = 0U; index < count; index++) {
			select_region(index);
			if (read_region_base() == expected_regions[i].addr) {
				break;
			}
		}
		zassert_true(index < count, "region 0x%x was not programmed",
			     expected_regions[i].addr);
		check_region(index, &expected_regions[i]);
	}
}

ZTEST_SUITE(arm_mpu_mem_attr, NULL, NULL, NULL, NULL, NULL);
