/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/dt-bindings/reset/rk3588-cru-reset.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "reset_rk3588_cru.h"

extern const struct reset_driver_api reset_rk3588_driver_api;

#define FAKE_CRU_SIZE      0x31000U
#define CRU_SOFTRST_CON(n) (((n) * 4U) + 0xA00U)

static uint32_t fake_regs[FAKE_CRU_SIZE / sizeof(uint32_t)];
static struct reset_rk3588_config fake_config;
static struct reset_rk3588_data fake_data;
static struct device_state fake_state;
static struct device fake_dev = {
	.name = "cru_rst_fake",
	.config = &fake_config,
	.data = &fake_data,
	.api = &reset_rk3588_driver_api,
	.state = &fake_state,
};

static uint32_t reg_read(uint32_t offset)
{
	return fake_regs[offset / sizeof(uint32_t)];
}

static void rk3588_cru_reset_before(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)memset(fake_regs, 0, sizeof(fake_regs));
	(void)memset(&fake_config, 0, sizeof(fake_config));
	(void)memset(&fake_data, 0, sizeof(fake_data));
	(void)memset(&fake_state, 0, sizeof(fake_state));

	fake_state.initialized = true;
#ifdef DEVICE_MMIO_IS_IN_RAM
	fake_data._mmio = (mm_reg_t)fake_regs;
#else
	fake_config._mmio.addr = (mm_reg_t)fake_regs;
#endif
}

ZTEST(rk3588_cru_reset, test_01_line_assert_deassert_toggle)
{
	const uint32_t id = SRST_P_SARADC;
	const uint32_t offset = CRU_SOFTRST_CON(11U);
	const uint32_t mask = BIT(14);
	uint8_t status = 0U;

	zassert_equal(reset_line_assert(&fake_dev, id), 0);
	zassert_equal(reg_read(offset), (mask << 16) | mask);
	zassert_equal(reset_status(&fake_dev, id, &status), 0);
	zassert_equal(status, 1U);

	zassert_equal(reset_line_deassert(&fake_dev, id), 0);
	zassert_equal(reg_read(offset), mask << 16);
	zassert_equal(reset_status(&fake_dev, id, &status), 0);
	zassert_equal(status, 0U);

	/* Toggle ends with the line released. */
	zassert_equal(reset_line_toggle(&fake_dev, id), 0);
	zassert_equal(reg_read(offset), mask << 16);
	zassert_equal(reset_status(&fake_dev, id, &status), 0);
	zassert_equal(status, 0U);
}

ZTEST(rk3588_cru_reset, test_02_line_id_decode)
{
	static const struct {
		uint32_t id;
		uint32_t con;
		uint8_t bit;
	} lines[] = {
		{SRST_P_I2C1, 10U, 8U},
		{SRST_P_UART2, 12U, 3U},
		{SRST_S_UART2, 13U, 0U},
		{SRST_P_WDT0, 15U, 0U},
		{SRST_P_BUSTIMER0, 15U, 12U},
		{SRST_A_USB3OTG0, 42U, 4U},
		{SRST_P_USB2PHY_U3_0_GRF0, 72U, 8U},
		{SRST_OTGPHY_U3_0, 0xC004U, 7U},
	};
	uint8_t status;

	for (size_t i = 0U; i < ARRAY_SIZE(lines); i++) {
		const uint32_t offset = CRU_SOFTRST_CON(lines[i].con);
		const uint32_t bit = lines[i].bit;

		zassert_equal(lines[i].id, (lines[i].con * 16U) + bit);
		zassert_equal(reset_line_assert(&fake_dev, lines[i].id), 0);
		zassert_equal(reg_read(offset) & BIT(bit), BIT(bit));
		zassert_equal(reset_status(&fake_dev, lines[i].id, &status), 0);
		zassert_equal(status, 1U);
		zassert_equal(reset_line_deassert(&fake_dev, lines[i].id), 0);
		zassert_equal(reg_read(offset) & BIT(bit), 0U);
		zassert_equal(reset_status(&fake_dev, lines[i].id, &status), 0);
		zassert_equal(status, 0U);
	}
}

ZTEST(rk3588_cru_reset, test_03_invalid_ids_and_bounds)
{
	static const uint32_t bad_ids[] = {0U, 15U, 1248U, 786416U, 786528U, 0x200000U};
	static const uint32_t edge_ids[] = {16U, 1247U, 786432U, 786527U};
	uint8_t status = 0xFFU;

	for (size_t i = 0U; i < ARRAY_SIZE(bad_ids); i++) {
		const uint32_t id = bad_ids[i];

		zassert_equal(reset_status(&fake_dev, id, &status), -EINVAL);
		zassert_equal(status, 0xFFU);
		zassert_equal(reset_line_assert(&fake_dev, id), -EINVAL);
		zassert_equal(reset_line_deassert(&fake_dev, id), -EINVAL);
		zassert_equal(reset_line_toggle(&fake_dev, id), -EINVAL);
	}

	/* Rejected IDs must not have touched any fake MMIO register. */
	for (size_t i = 0U; i < ARRAY_SIZE(fake_regs); i++) {
		zassert_equal(fake_regs[i], 0U);
	}

	/* First/last valid IDs of each SOFTRST_CON range remain accepted. */
	for (size_t i = 0U; i < ARRAY_SIZE(edge_ids); i++) {
		zassert_equal(reset_line_assert(&fake_dev, edge_ids[i]), 0);
		zassert_equal(reset_status(&fake_dev, edge_ids[i], &status), 0);
		zassert_equal(status, 1U);
		zassert_equal(reset_line_deassert(&fake_dev, edge_ids[i]), 0);
	}
}

ZTEST_SUITE(rk3588_cru_reset, NULL, NULL, rk3588_cru_reset_before, NULL, NULL);
