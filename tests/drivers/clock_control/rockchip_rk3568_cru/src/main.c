/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Zifeng Su
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/dt-bindings/clock/rk3568-cru.h>
#include <zephyr/dt-bindings/reset/rk3568-cru-reset.h>
#include <zephyr/sys/printk.h>
#include <zephyr/ztest.h>

static const struct device *const cru_clk = DEVICE_DT_GET(DT_NODELABEL(cru_clk));
static const struct device *const cru_rst = DEVICE_DT_GET(DT_NODELABEL(cru_rst));
static const struct device *const pmucru_clk = DEVICE_DT_GET(DT_NODELABEL(pmucru_clk));
static const struct device *const pmucru_rst = DEVICE_DT_GET(DT_NODELABEL(pmucru_rst));

static inline clock_control_subsys_t subsys(uint32_t id)
{
	return (clock_control_subsys_t)(uintptr_t)id;
}

static inline clock_control_subsys_rate_t rate_arg(uint32_t hz)
{
	return (clock_control_subsys_rate_t)(uintptr_t)hz;
}

static uint32_t rate_of(const struct device *dev, uint32_t id)
{
	uint32_t rate = 0U;
	int ret = clock_control_get_rate(dev, subsys(id), &rate);

	zassert_equal(ret, 0, "get_rate(%u) failed: %d", id, ret);
	zassert_true(rate > 0U, "rate of clock %u is zero", id);

	return rate;
}

/* True if rate == parent / d for some integer divider d in [1, max_div] */
static bool is_divided_from(uint32_t parent, uint32_t rate, uint32_t max_div)
{
	for (uint32_t d = 1U; d <= max_div; d++) {
		if (((parent + (d / 2U)) / d) == rate) {
			return true;
		}
	}

	return false;
}

ZTEST(rk3568_cru, test_01_devices_ready)
{
	zassert_true(device_is_ready(cru_clk), "cru_clk not ready");
	zassert_true(device_is_ready(cru_rst), "cru_rst not ready");
	zassert_true(device_is_ready(pmucru_clk), "pmucru_clk not ready");
	zassert_true(device_is_ready(pmucru_rst), "pmucru_rst not ready");
}

ZTEST(rk3568_cru, test_02_pll_rates)
{
	struct {
		const struct device *dev;
		uint16_t id;
		const char *name;
	} plls[] = {
		{cru_clk, PLL_APLL, "APLL"},    {cru_clk, PLL_GPLL, "GPLL"},
		{cru_clk, PLL_CPLL, "CPLL"},    {cru_clk, PLL_NPLL, "NPLL"},
		{cru_clk, PLL_VPLL, "VPLL"},    {pmucru_clk, PLL_PPLL, "PPLL"},
		{pmucru_clk, PLL_HPLL, "HPLL"},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(plls); i++) {
		uint32_t rate = rate_of(plls[i].dev, plls[i].id);

		zassert_true(rate >= MHZ(24), "%s rate too low: %u", plls[i].name, rate);
		zassert_true(rate <= MHZ(2400U), "%s rate too high: %u", plls[i].name, rate);
		printk("  [PLL] %s = %u Hz (%u kHz)\n", plls[i].name, rate, rate / 1000U);
	}
}

ZTEST(rk3568_cru, test_03_bus_and_peripheral_rates)
{
	struct {
		const struct device *dev;
		uint16_t id;
		const char *name;
	} clks[] = {
		{cru_clk, ACLK_BUS, "ACLK_BUS"},           {cru_clk, PCLK_BUS, "PCLK_BUS"},
		{cru_clk, ACLK_TOP_HIGH, "ACLK_TOP_HIGH"}, {cru_clk, HCLK_TOP, "HCLK_TOP"},
		{cru_clk, PCLK_TOP, "PCLK_TOP"},           {cru_clk, SCLK_UART2, "SCLK_UART2"},
		{cru_clk, CLK_SARADC, "CLK_SARADC"},       {cru_clk, TCLK_WDT_NS, "TCLK_WDT_NS"},
		{cru_clk, CLK_I2C1, "CLK_I2C1"},           {cru_clk, CLK_SPI0, "CLK_SPI0"},
		{cru_clk, CLK_PWM1, "CLK_PWM1"},           {cru_clk, USB480M, "USB480M"},
		{pmucru_clk, PCLK_PMU, "PCLK_PMU"},        {pmucru_clk, DBCLK_GPIO0, "DBCLK_GPIO0"},
		{pmucru_clk, SCLK_UART0, "SCLK_UART0"},
	};
	uint32_t gpll = rate_of(cru_clk, PLL_GPLL);
	uint32_t aclk_bus = rate_of(cru_clk, ACLK_BUS);
	uint32_t pclk_bus = rate_of(cru_clk, PCLK_BUS);
	uint32_t usb480m = rate_of(cru_clk, USB480M);

	for (size_t i = 0U; i < ARRAY_SIZE(clks); i++) {
		uint32_t rate = rate_of(clks[i].dev, clks[i].id);

		printk("  [CLK] %s = %u Hz (%u kHz)\n", clks[i].name, rate, rate / 1000U);
	}

	/* Bus hierarchy and divider-chain invariants */
	zassert_true(pclk_bus <= aclk_bus, "PCLK_BUS (%u) > ACLK_BUS (%u)", pclk_bus, aclk_bus);
	zassert_true((aclk_bus == MHZ(24)) || is_divided_from(gpll, aclk_bus, 32U),
		     "ACLK_BUS (%u) is not derived from GPLL (%u)", aclk_bus, gpll);

	/* Pure gates must report exactly their parent's rate */
	zassert_equal(rate_of(cru_clk, CLK_I2C1), rate_of(cru_clk, CLK_I2C));
	zassert_equal(rate_of(pmucru_clk, PCLK_PMU), rate_of(pmucru_clk, PCLK_PDPMU));
	zassert_true(rate_of(pmucru_clk, PCLK_PDPMU) <= rate_of(pmucru_clk, CLK_PDPMU));

	/* usb480m mux: xin24m, USB PHY 480 MHz, or 32.768 kHz */
	zassert_true((usb480m == MHZ(24)) || (usb480m == MHZ(480)) || (usb480m == 32768U),
		     "unexpected USB480M rate %u", usb480m);
}

ZTEST(rk3568_cru, test_04_gate_control_and_critical_protection)
{
	clock_control_subsys_t saradc = subsys(PCLK_SARADC);
	enum clock_control_status orig = clock_control_get_status(cru_clk, saradc);
	uint32_t dummy = 0U;

	zassert_equal(clock_control_off(cru_clk, saradc), 0, "gate off failed");
	zassert_equal(clock_control_get_status(cru_clk, saradc), CLOCK_CONTROL_STATUS_OFF,
		      "expected OFF");
	zassert_equal(clock_control_on(cru_clk, saradc), 0, "gate on failed");
	zassert_equal(clock_control_get_status(cru_clk, saradc), CLOCK_CONTROL_STATUS_ON,
		      "expected ON");
	if (orig == CLOCK_CONTROL_STATUS_OFF) {
		zassert_equal(clock_control_off(cru_clk, saradc), 0);
	}

	/* Critical bus roots must reject off() */
	zassert_equal(clock_control_off(cru_clk, subsys(PCLK_BUS)), -EPERM,
		      "PCLK_BUS should be critical");
	zassert_equal(clock_control_off(pmucru_clk, subsys(PCLK_PDPMU)), -EPERM,
		      "PCLK_PDPMU should be critical");
	zassert_equal(clock_control_off(pmucru_clk, subsys(PCLK_PMU)), -EPERM,
		      "PCLK_PMU should be critical");

	/* Invalid and internal clock IDs must be rejected */
	zassert_equal(clock_control_on(cru_clk, subsys(9999U)), -EINVAL);
	zassert_equal(clock_control_get_rate(cru_clk, subsys(9999U), &dummy), -ENOTSUP);
	zassert_equal(clock_control_get_rate(cru_clk, subsys(0xFFFFU), &dummy), -ENOTSUP);
}

ZTEST(rk3568_cru, test_05_reset_assert_deassert_toggle)
{
	uint8_t st = 0xFFU;

	zassert_equal(reset_line_assert(cru_rst, SRST_P_SARADC), 0);
	zassert_equal(reset_status(cru_rst, SRST_P_SARADC, &st), 0);
	zassert_equal(st, 1U, "CRU reset should be asserted");

	zassert_equal(reset_line_deassert(cru_rst, SRST_P_SARADC), 0);
	zassert_equal(reset_status(cru_rst, SRST_P_SARADC, &st), 0);
	zassert_equal(st, 0U, "CRU reset should be deasserted");

	zassert_equal(reset_line_toggle(cru_rst, SRST_P_SARADC), 0);
	zassert_equal(reset_status(cru_rst, SRST_P_SARADC, &st), 0);
	zassert_equal(st, 0U, "CRU reset should be deasserted after toggle");

	/* PMUCRU reset controller (PWM0 is unused; I2C0 usually hosts the PMIC) */
	zassert_equal(reset_line_assert(pmucru_rst, SRST_PWM0), 0);
	zassert_equal(reset_status(pmucru_rst, SRST_PWM0, &st), 0);
	zassert_equal(st, 1U, "PMUCRU reset should be asserted");
	zassert_equal(reset_line_deassert(pmucru_rst, SRST_PWM0), 0);
	zassert_equal(reset_status(pmucru_rst, SRST_PWM0, &st), 0);
	zassert_equal(st, 0U, "PMUCRU reset should be deasserted");
	zassert_equal(reset_line_toggle(pmucru_rst, SRST_PWM0), 0);
	zassert_equal(reset_status(pmucru_rst, SRST_PWM0, &st), 0);
	zassert_equal(st, 0U, "PMUCRU reset should be deasserted after toggle");

	/* Out-of-range reset IDs must fail with -EINVAL across all API operations */
	zassert_equal(reset_status(cru_rst, 480U, &st), -EINVAL);
	zassert_equal(reset_line_assert(cru_rst, 480U), -EINVAL);
	zassert_equal(reset_line_deassert(cru_rst, 480U), -EINVAL);
	zassert_equal(reset_line_toggle(cru_rst, 480U), -EINVAL);
	zassert_equal(reset_status(pmucru_rst, 16U, &st), -EINVAL);
	zassert_equal(reset_line_assert(pmucru_rst, 16U), -EINVAL);
	zassert_equal(reset_line_deassert(pmucru_rst, 16U), -EINVAL);
	zassert_equal(reset_line_toggle(pmucru_rst, 16U), -EINVAL);
}

ZTEST(rk3568_cru, test_06_set_rate)
{
	uint32_t orig = rate_of(cru_clk, CLK_SPI0);
	uint32_t cpll_100m = rate_of(cru_clk, CPLL_100M);
	uint32_t can_orig = rate_of(cru_clk, CLK_CAN0);
	uint32_t cpll = rate_of(cru_clk, PLL_CPLL);
	uint32_t can_expected = (cpll + 6U) / 12U;
	uint32_t can_req = (cpll / 12U) + 1U;
	uint32_t rate;
	uint32_t roundtrip;

	/*
	 * CLK_SPI0 2-bit mux: gpll_200m (0b00), xin24m (0b01), or cpll_100m (0b10).
	 * Switch 0b10 -> 0b01 -> 0b00 to exercise clearing and setting both mux bits.
	 */
	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_SPI0), rate_arg(cpll_100m)), 0);
	rate = rate_of(cru_clk, CLK_SPI0);
	zassert_equal(rate, cpll_100m, "CLK_SPI0 expected %u Hz, got %u", cpll_100m, rate);

	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_SPI0), rate_arg(MHZ(24))), 0);
	rate = rate_of(cru_clk, CLK_SPI0);
	zassert_equal(rate, MHZ(24), "CLK_SPI0 expected 24 MHz, got %u", rate);

	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_SPI0), rate_arg(MHZ(200))), 0);
	rate = rate_of(cru_clk, CLK_SPI0);
	zassert_true((rate > cpll_100m) && (rate <= MHZ(200)), "CLK_SPI0 got %u", rate);
	printk("  [SET] CLK_SPI0: %u -> 24000000 -> %u Hz (restoring %u)\n", cpll_100m, rate, orig);

	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_SPI0), rate_arg(orig)), 0);
	zassert_equal(rate_of(cru_clk, CLK_SPI0), orig, "CLK_SPI0 not restored");

	/*
	 * Non-exact divider round-trip regression: CPLL / 12 rounds down (e.g.
	 * 83,333,334 Hz -> 83,333,333 Hz for 1 GHz CPLL). Reapplying the rounded-down
	 * rate returned by get_rate() must keep the floor divider rather than rounding
	 * the divider up and dropping the frequency.
	 */
	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_CAN0), rate_arg(can_req)), 0);
	rate = rate_of(cru_clk, CLK_CAN0);
	zassert_equal(rate, can_expected, "CLK_CAN0 expected %u Hz, got %u", can_expected, rate);
	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_CAN0), rate_arg(rate)), 0);
	roundtrip = rate_of(cru_clk, CLK_CAN0);
	zassert_equal(roundtrip, rate, "CLK_CAN0 round-trip drifted: %u -> %u", rate, roundtrip);
	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_CAN0), rate_arg(can_orig)), 0);
	zassert_equal(rate_of(cru_clk, CLK_CAN0), can_orig, "CLK_CAN0 not restored");

	/* Rates below every reachable candidate must fail */
	zassert_equal(clock_control_set_rate(cru_clk, subsys(CLK_SPI0), rate_arg(1000U)), -EINVAL);

	/* Critical clocks and gate-only clocks must be refused */
	zassert_equal(clock_control_set_rate(cru_clk, subsys(ACLK_BUS), rate_arg(MHZ(100))),
		      -EPERM);
	zassert_equal(clock_control_set_rate(cru_clk, subsys(USB480M), rate_arg(MHZ(24))), -EPERM);
	zassert_equal(clock_control_set_rate(pmucru_clk, subsys(CLK_PDPMU), rate_arg(MHZ(200))),
		      -EPERM);
	zassert_equal(clock_control_set_rate(cru_clk, subsys(PCLK_SPI0), rate_arg(MHZ(24))),
		      -ENOTSUP);
}

ZTEST(rk3568_cru, test_07_pmucru_external_parents)
{
	uint32_t ppll = rate_of(pmucru_clk, PLL_PPLL);
	uint32_t gpll = rate_of(cru_clk, PLL_GPLL);
	uint32_t cpll = rate_of(cru_clk, PLL_CPLL);
	uint32_t usb480m = rate_of(cru_clk, USB480M);
	uint32_t pdpmu = rate_of(pmucru_clk, CLK_PDPMU);
	uint32_t uart0_div = rate_of(pmucru_clk, CLK_UART0_DIV);

	printk("  [EXT] CLK_PDPMU = %u Hz, CLK_UART0_DIV = %u Hz\n", pdpmu, uart0_div);

	/* clk_pdpmu selects PPLL or GPLL (GPLL lives in the main CRU) */
	zassert_true((pdpmu == ppll) || (pdpmu == gpll), "CLK_PDPMU (%u) matches no parent", pdpmu);

	/* sclk_uart0_div: PPLL, usb480m, CPLL, or GPLL divided by 1..128 */
	zassert_true(is_divided_from(ppll, uart0_div, 128U) ||
			     is_divided_from(usb480m, uart0_div, 128U) ||
			     is_divided_from(cpll, uart0_div, 128U) ||
			     is_divided_from(gpll, uart0_div, 128U),
		     "CLK_UART0_DIV (%u) is not derived from any parent", uart0_div);

	/*
	 * Actively exercise cross-controller parent lookup when UART0 is unused:
	 * request CPLL / 2 (500 MHz), which exceeds local PPLL (200 MHz) and forces
	 * PMUCRU to resolve and select an external main-CRU parent.
	 */
	if (!DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(uart0))) {
		uint32_t ext_req = cpll / 2U;
		uint32_t switched;

		zassert_true(ext_req > ppll, "CPLL/2 (%u) must exceed PPLL (%u)", ext_req, ppll);
		zassert_equal(clock_control_set_rate(pmucru_clk, subsys(CLK_UART0_DIV),
						     rate_arg(ext_req)),
			      0);
		switched = rate_of(pmucru_clk, CLK_UART0_DIV);
		zassert_equal(switched, ext_req, "CLK_UART0_DIV expected %u Hz, got %u", ext_req,
			      switched);

		zassert_equal(clock_control_set_rate(pmucru_clk, subsys(CLK_UART0_DIV),
						     rate_arg(uart0_div)),
			      0);
		zassert_equal(rate_of(pmucru_clk, CLK_UART0_DIV), uart0_div,
			      "CLK_UART0_DIV not restored");
	}
}

ZTEST_SUITE(rk3568_cru, NULL, NULL, NULL, NULL, NULL);
