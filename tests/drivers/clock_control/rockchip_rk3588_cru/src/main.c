/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/rockchip_rk3588.h>
#include <zephyr/dt-bindings/clock/rk3588-cru.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "clock_control_rk3588_cru.h"

extern const struct clock_control_driver_api clock_control_rk3588_api;

int rk3588_cru_apply_assigned_pairs(mm_reg_t base, const uint32_t *parent_pairs,
				    size_t parent_pairs_len, const uint32_t *rate_pairs,
				    size_t rate_pairs_len);

#define FAKE_CRU_SIZE      0x31000U
#define CRU_MODE_CON0      0x280U
#define CRU_PLL_CON(n)     ((n) * 4U)
#define CRU_CLKSEL_CON(n)  (((n) * 4U) + 0x300U)
#define CRU_CLKGATE_CON(n) (((n) * 4U) + 0x800U)

#define GPLL_CON        112U
#define CPLL_CON        104U
#define GPLL_MODE_SHIFT 2U
#define CPLL_MODE_SHIFT 8U

#define HZ_MHZ(_hz) ((_hz) * 1000000U)

static uint32_t fake_regs[FAKE_CRU_SIZE / sizeof(uint32_t)];
static struct clock_control_rk3588_config fake_clk_config;
static struct clock_control_rk3588_data fake_clk_data;
static struct device_state fake_clk_state;
static struct device fake_clk_dev = {
	.name = "cru_clk_fake",
	.config = &fake_clk_config,
	.data = &fake_clk_data,
	.api = &clock_control_rk3588_api,
	.state = &fake_clk_state,
};

static inline clock_control_subsys_t subsys(uint32_t id)
{
	return (clock_control_subsys_t)(uintptr_t)id;
}

static inline clock_control_subsys_rate_t rate_arg(uint32_t hz)
{
	return (clock_control_subsys_rate_t)(uintptr_t)hz;
}

static uint32_t reg_read(uint32_t offset)
{
	return fake_regs[offset / sizeof(uint32_t)];
}

static void reg_write(uint32_t offset, uint32_t value)
{
	fake_regs[offset / sizeof(uint32_t)] = value;
}

static void pll_program(uint32_t con, uint32_t mode_shift, uint32_t m, uint32_t p, uint32_t s)
{
	uint32_t mode = reg_read(CRU_MODE_CON0);

	reg_write(CRU_PLL_CON(con), m & GENMASK(9, 0));
	reg_write(CRU_PLL_CON(con + 1U), (p & GENMASK(5, 0)) | ((s & GENMASK(2, 0)) << 6));
	reg_write(CRU_PLL_CON(con + 2U), 0U);

	mode &= ~(GENMASK(1, 0) << mode_shift);
	mode |= 1U << mode_shift;
	reg_write(CRU_MODE_CON0, mode);
}

static uint32_t rate_of(const struct device *dev, uint32_t id)
{
	uint32_t rate = 0U;
	int ret = clock_control_get_rate(dev, subsys(id), &rate);

	zassert_equal(ret, 0, "get_rate(%u) failed: %d", id, ret);
	zassert_true(rate > 0U, "rate of clock %u is zero", id);

	return rate;
}

static void rk3588_cru_before(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)memset(fake_regs, 0, sizeof(fake_regs));
	(void)memset(&fake_clk_config, 0, sizeof(fake_clk_config));
	(void)memset(&fake_clk_data, 0, sizeof(fake_clk_data));
	(void)memset(&fake_clk_state, 0, sizeof(fake_clk_state));

	fake_clk_state.initialized = true;
#ifdef DEVICE_MMIO_IS_IN_RAM
	fake_clk_data._mmio = (mm_reg_t)fake_regs;
#else
	fake_clk_config._mmio.addr = (mm_reg_t)fake_regs;
#endif

	/* GPLL = 24 MHz * 99 / 2 = 1188 MHz, CPLL = 24 MHz * 100 / 2 = 1200 MHz. */
	pll_program(GPLL_CON, GPLL_MODE_SHIFT, 99U, 2U, 0U);
	pll_program(CPLL_CON, CPLL_MODE_SHIFT, 100U, 2U, 0U);
}

ZTEST(rk3588_cru, test_01_pll_and_lookup)
{
	uint32_t rate = 0U;

	zassert_true(device_is_ready(&fake_clk_dev));
	zassert_equal(rate_of(&fake_clk_dev, PLL_GPLL), HZ_MHZ(1188));
	zassert_equal(rate_of(&fake_clk_dev, PLL_CPLL), HZ_MHZ(1200));

	zassert_equal(clock_control_get_rate(&fake_clk_dev, subsys(0xDEADU), &rate), -EINVAL);
	zassert_equal(clock_control_get_rate(&fake_clk_dev, subsys(RK3588_CRU_CLK_XIN24M), &rate),
		      -EINVAL);
	zassert_equal(clock_control_get_rate(&fake_clk_dev, subsys(RK3588_CRU_CLK_XIN32K), &rate),
		      -EINVAL);
}

ZTEST(rk3588_cru, test_02_configure_parent)
{
	struct rk3588_cru_clk_sel sel = {
		.parent_id = RK3588_CRU_CLK_XIN24M,
	};

	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(CLK_UART4), &sel), 0);
	zassert_equal(rate_of(&fake_clk_dev, CLK_UART4), HZ_MHZ(24));
	zassert_equal(reg_read(CRU_CLKSEL_CON(49)), (GENMASK(1, 0) << 16) | 2U);

	sel.parent_id = CLK_SPI0;
	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(CLK_UART4), &sel), -EINVAL);

	sel.parent_id = CLK_UART4_SRC;
	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(SCLK_UART4), &sel), -ENOTSUP);

	sel.parent_id = RK3588_CRU_CLK_GMAC0_PTPREF_IO;
	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(CLK_GMAC0_PTP_REF), &sel),
		      -ENOTSUP);

	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(0xDEADU), &sel), -EINVAL);
	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(CLK_UART4), NULL), -EINVAL);
}

ZTEST(rk3588_cru, test_03_set_rate_roundtrip)
{
	uint32_t target = HZ_MHZ(1200) / 7U;
	uint32_t rate;
	uint32_t csel;

	zassert_equal(
		clock_control_set_rate(&fake_clk_dev, subsys(CLK_UART4_SRC), rate_arg(target)), 0);
	rate = rate_of(&fake_clk_dev, CLK_UART4_SRC);
	zassert_equal(rate, 171428571U);

	csel = reg_read(CRU_CLKSEL_CON(47));
	zassert_equal((csel >> 7) & 0x1U, 1U, "expected CPLL parent");
	zassert_equal((csel >> 2) & 0x1FU, 6U, "expected divider 7");

	zassert_equal(clock_control_set_rate(&fake_clk_dev, subsys(CLK_UART4_SRC), rate_arg(rate)),
		      0);
	zassert_equal(rate_of(&fake_clk_dev, CLK_UART4_SRC), rate, "set_rate round-trip drifted");

	zassert_equal(
		clock_control_set_rate(&fake_clk_dev, subsys(SCLK_UART4), rate_arg(HZ_MHZ(24))),
		-ENOTSUP);
	zassert_equal(clock_control_set_rate(&fake_clk_dev, subsys(CLK_UART4_SRC), rate_arg(0U)),
		      -EINVAL);
}

ZTEST(rk3588_cru, test_04_assigned_pairs_keep_parent)
{
	static const uint32_t parents[] = {CLK_UART9_SRC, PLL_GPLL};
	static const uint32_t rates[] = {CLK_UART9_SRC, HZ_MHZ(48)};
	uint32_t csel;

	zassert_equal(rk3588_cru_apply_assigned_pairs((mm_reg_t)fake_regs, parents,
						      ARRAY_SIZE(parents), rates,
						      ARRAY_SIZE(rates)),
		      0);

	/* Auto selection would pick CPLL/25 = 48 MHz; the explicit parent must win. */
	zassert_equal(rate_of(&fake_clk_dev, CLK_UART9_SRC), 47520000U);
	csel = reg_read(CRU_CLKSEL_CON(57));
	zassert_equal((csel >> 7) & 0x1U, 0U, "expected GPLL parent");
	zassert_equal((csel >> 2) & 0x1FU, 24U, "expected divider 25");
}

ZTEST(rk3588_cru, test_05_assigned_pairs_auto_parent)
{
	static const uint32_t parents[] = {CLK_UART7, CLK_UART7_SRC};
	static const uint32_t rates[] = {CLK_UART7, HZ_MHZ(48)};
	uint32_t csel;

	zassert_equal(rk3588_cru_apply_assigned_pairs((mm_reg_t)fake_regs, parents,
						      ARRAY_SIZE(parents), rates,
						      ARRAY_SIZE(rates)),
		      0);

	zassert_equal(rate_of(&fake_clk_dev, CLK_UART7), HZ_MHZ(48));
	zassert_equal(reg_read(CRU_CLKSEL_CON(55)) & GENMASK(1, 0), 0U,
		      "expected CLK_UART7 parent SRC");
	csel = reg_read(CRU_CLKSEL_CON(53));
	zassert_equal((csel >> 7) & 0x1U, 1U, "expected CPLL parent");
	zassert_equal((csel >> 2) & 0x1FU, 24U, "expected divider 25");
}

ZTEST(rk3588_cru, test_06_assigned_pairs_errors)
{
	static const uint32_t bad_clock[] = {0xDEADU, RK3588_CRU_CLK_XIN24M};
	static const uint32_t bad_parent[] = {CLK_UART4, CLK_SPI0};
	static const uint32_t zero_rate[] = {CLK_UART4, 0U};
	static const uint32_t fixed_parent[] = {CLK_SPI0, RK3588_CRU_CLK_XIN24M};
	static const uint32_t too_low_rate[] = {CLK_SPI0, HZ_MHZ(1)};

	zassert_equal(rk3588_cru_apply_assigned_pairs((mm_reg_t)fake_regs, bad_clock,
						      ARRAY_SIZE(bad_clock), NULL, 0U),
		      -EINVAL);
	zassert_equal(rk3588_cru_apply_assigned_pairs((mm_reg_t)fake_regs, bad_parent,
						      ARRAY_SIZE(bad_parent), NULL, 0U),
		      -EINVAL);
	zassert_equal(rk3588_cru_apply_assigned_pairs((mm_reg_t)fake_regs, NULL, 0U, zero_rate,
						      ARRAY_SIZE(zero_rate)),
		      -EINVAL);
	zassert_equal(rk3588_cru_apply_assigned_pairs((mm_reg_t)fake_regs, fixed_parent,
						      ARRAY_SIZE(fixed_parent), too_low_rate,
						      ARRAY_SIZE(too_low_rate)),
		      -EINVAL);
}

ZTEST(rk3588_cru, test_07_gates_and_critical)
{
	struct rk3588_cru_clk_sel sel = {.parent_id = CLK_UART4_FRAC};

	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_150M_SRC)), -EPERM);
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_BUS_TIMER_ROOT)), -EPERM);
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_PMU1_50M_SRC)), -EPERM);

	/* SCLK_UART4 is enabled and its selected parent chain uses CLK_UART4_SRC. */
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_UART4_SRC)), -EBUSY);
	zassert_equal(reg_read(CRU_CLKGATE_CON(12)) & BIT(11), 0U);

	zassert_equal(clock_control_off(&fake_clk_dev, subsys(SCLK_UART4)), 0);
	zassert_equal(reg_read(CRU_CLKGATE_CON(13)) & BIT(6), BIT(6));
	zassert_equal(clock_control_on(&fake_clk_dev, subsys(SCLK_UART4)), 0);
	zassert_equal(reg_read(CRU_CLKGATE_CON(13)) & BIT(6), 0U);

	/* Switch selector to FRAC: SRC and FRAC remain on the active chain. */
	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(CLK_UART4), &sel), 0);
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_UART4_SRC)), -EBUSY);
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_UART4_FRAC)), -EBUSY);

	/* Move selector to XIN24M: enabled FRAC gate still holds SRC. */
	sel.parent_id = RK3588_CRU_CLK_XIN24M;
	zassert_equal(clock_control_configure(&fake_clk_dev, subsys(CLK_UART4), &sel), 0);
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_UART4_SRC)), -EBUSY);
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_UART4_FRAC)), 0);

	/* With FRAC also gated off, nothing selects SRC any longer. */
	zassert_equal(clock_control_off(&fake_clk_dev, subsys(CLK_UART4_SRC)), 0);
}

ZTEST(rk3588_cru, test_08_frac_set_rate)
{
	/* CLK_UART2_SRC: mux GPLL (1188 MHz), divider field 6 -> divisor 7. */
	reg_write(CRU_CLKSEL_CON(43), 6U << 2);

	/* 1188 MHz / 7 * 224 / 20625 = 1843200 Hz exactly. */
	zassert_equal(
		clock_control_set_rate(&fake_clk_dev, subsys(CLK_UART2_FRAC), rate_arg(1843200U)),
		0);
	zassert_equal(reg_read(CRU_CLKSEL_CON(44)), (224U << 16) | 20625U);
	zassert_equal(rate_of(&fake_clk_dev, CLK_UART2_FRAC), 1843200U);

	/* Above exact parent rate (1188 MHz / 7 < 170 MHz) is refused. */
	zassert_equal(clock_control_set_rate(&fake_clk_dev, subsys(CLK_UART2_FRAC),
					     rate_arg(HZ_MHZ(170))),
		      -EINVAL);

	/* Parent at divider 1: 65537 / 1188000000 does not fit 16-bit num/den. */
	reg_write(CRU_CLKSEL_CON(43), 0U);
	zassert_equal(
		clock_control_set_rate(&fake_clk_dev, subsys(CLK_UART2_FRAC), rate_arg(65537U)),
		-ERANGE);
	zassert_equal(reg_read(CRU_CLKSEL_CON(44)), (224U << 16) | 20625U);
}

ZTEST_SUITE(rk3588_cru, NULL, NULL, rk3588_cru_before, NULL, NULL);
