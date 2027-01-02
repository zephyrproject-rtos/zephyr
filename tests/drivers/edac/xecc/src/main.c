/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/edac.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fsl_xecc.h>

#define XECC_NODE    DT_CHOSEN(zephyr_edac)
#define SDRAM_REGION DT_PHANDLE(XECC_NODE, memory_region)
#define SDRAM_ADDR   DT_REG_ADDR(SDRAM_REGION)
#define SDRAM_SIZE   DT_REG_SIZE(SDRAM_REGION)

static const struct device *const xecc = DEVICE_DT_GET(XECC_NODE);
static K_SEM_DEFINE(event, 0, 1);
static uint32_t reported_errors;

static void *setup(void)
{
	zassert_true(device_is_ready(xecc), "XECC requires an EVKB with XECC_ENABLE set");
	return NULL;
}

static void notify(const struct device *dev, void *data)
{
	ARG_UNUSED(dev);

	reported_errors = *(uint32_t *)data;
	k_sem_give(&event);
}

ZTEST(edac_xecc, test_scrubbed_sdram)
{
	int corrected = edac_errors_cor_get(xecc);
	int uncorrectable = edac_errors_uc_get(xecc);

	for (uintptr_t addr = SDRAM_ADDR; addr < SDRAM_ADDR + SDRAM_SIZE;
	     addr += sizeof(uint32_t)) {
		zassert_equal(sys_read32(addr), 0U, "SDRAM was not initialized at %p",
			      (void *)addr);
	}

	zassert_equal(edac_errors_cor_get(xecc), corrected);
	zassert_equal(edac_errors_uc_get(xecc), uncorrectable);
}

ZTEST(edac_xecc, test_single_bit_correction)
{
	XECC_Type *base = (XECC_Type *)DT_REG_ADDR(XECC_NODE);
	const uint32_t expected = 0xe319a47cU;
	int corrected = edac_errors_cor_get(xecc);
	int uncorrectable = edac_errors_uc_get(xecc);
	uint64_t error_addr;
	uint32_t actual;
	unsigned int key;
	int ret;

	zassert_ok(edac_notify_callback_set(xecc, notify));
	zassert_ok(XECC_ErrorInjection(base, BIT(7), 0U));

	/* Keep the error latched until the faulty word has been read and repaired. */
	key = irq_lock();
	sys_write32(expected, SDRAM_ADDR);
	barrier_dsync_fence_full();
	base->ERR_DATA_INJ = 0U;
	barrier_dsync_fence_full();

	actual = sys_read32(SDRAM_ADDR);
	sys_write32(0U, SDRAM_ADDR);
	barrier_dsync_fence_full();
	irq_unlock(key);
	ret = k_sem_take(&event, K_MSEC(100));
	zassert_ok(edac_notify_callback_set(xecc, NULL));

	zassert_equal(actual, expected, "XECC did not correct the data");
	zassert_ok(ret, "No XECC callback");
	zassert_equal(reported_errors, EDAC_ERROR_TYPE_DRAM_COR);
	zassert_equal(edac_errors_cor_get(xecc), corrected + 1);
	zassert_equal(edac_errors_uc_get(xecc), uncorrectable);
	zassert_ok(edac_ecc_error_log_get(xecc, &error_addr));
	zassert_equal(error_addr, SDRAM_ADDR);

	zassert_ok(edac_ecc_error_log_clear(xecc));
	zassert_ok(edac_ecc_error_log_get(xecc, &error_addr));
	zassert_equal(error_addr, 0);
	zassert_equal(edac_errors_cor_get(xecc), corrected + 1);
}

ZTEST_SUITE(edac_xecc, NULL, setup, NULL, NULL, NULL);
