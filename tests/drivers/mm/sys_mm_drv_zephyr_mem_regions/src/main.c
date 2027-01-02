/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/mm/system_mm.h>
#include <zephyr/ztest.h>

#define LOCAL_NODE DT_CHOSEN(zephyr_sram)

#define LOCAL_BASE ((uintptr_t)DT_REG_ADDR(LOCAL_NODE))
#define LOCAL_SIZE ((uintptr_t)DT_REG_SIZE(LOCAL_NODE))

/* Without an mapping, both conversions must return the address unchanged */
#define MAPPED_BASE ((uintptr_t)DT_REG_ADDR_BY_NAME(LOCAL_NODE, global))

/**
 * @brief Verify that k_mem_phys_addr() returns the mapping of a local address.
 *
 * Test steps:
 * - Convert the first and last byte of the RAM region and a static buffer.
 *
 * Expected result:
 * - Each address is moved by the offset between the global and local addresses,
 *   or returned unchanged if not in a mapped region.
 *
 * @see k_mem_phys_addr()
 */
ZTEST(phys_addr, test_sys_mm_drv_page_phys_get_in_range)
{
	static uint32_t buf[4];
	uintptr_t local = (uintptr_t)buf;
	int ret;
	uintptr_t phys;

	ret = sys_mm_drv_page_phys_get((void *)LOCAL_BASE, &phys);

	zassert_ok(ret);
	zassert_equal(phys, MAPPED_BASE);

	ret = sys_mm_drv_page_phys_get((void *)(LOCAL_BASE + LOCAL_SIZE - 1U), &phys);

	zassert_ok(ret);
	zassert_equal(phys, MAPPED_BASE + LOCAL_SIZE - 1U);

	ret = sys_mm_drv_page_phys_get(buf, &phys);

	zassert_ok(ret);
	zassert_equal(phys, local - LOCAL_BASE + MAPPED_BASE);
}

/**
 * @brief Verify that k_mem_phys_addr() returns the original local address.
 *
 * Test steps:
 * - Convert the first byte past the end of the RAM region.
 *
 * Expected result:
 * - The address is returned unchanged since it is not in a mapped region.
 *
 * @see k_mem_phys_addr()
 */
ZTEST(phys_addr, test_sys_mm_drv_page_phys_get_not_in_range)
{
	int ret;
	uintptr_t phys;
	uintptr_t addr = (uintptr_t)LOCAL_BASE + LOCAL_SIZE + 1U;

	ret = sys_mm_drv_page_phys_get((void *)addr, &phys);

	zassert_ok(ret);
	zassert_equal(phys, addr);
}

ZTEST_SUITE(phys_addr, NULL, NULL, NULL, NULL, NULL);
