/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/qcr373-clock.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

#include <bouffalolab/common/uart_reg.h>
#include <qualcomm/qcr373/bflb_soc.h>
#include <qualcomm/qcr373/glb_reg.h>
#include <qualcomm/qcr373/hbn_reg.h>
#include <qualcomm/qcr373/mcu_misc_reg.h>
#include <qualcomm/qcr373/pds_reg.h>

#define AP_CPU_NOMINAL_HZ 638976000U
#define AP_CPU_MARGIN_HZ  KHZ(5)
#define AP_BCLK_DIV       4U
#define AP_UART_DIV       4U
#define AP_XTAL_HZ        MHZ(40)
#define AP_MTIME_HZ       MHZ(1)
#define AP_ROOT_PLL_XTAL  3U
#define FLASH_SEL_XTAL    1U
#define SAMPLE_US         20000U

static const struct device *const clk = DEVICE_DT_GET(DT_NODELABEL(qcr373_clocks));

static uint32_t get_rate(uintptr_t id)
{
	clock_control_subsys_t subsys = (clock_control_subsys_t)id;
	uint32_t rate;

	zassert_ok(clock_control_get_rate(clk, subsys, &rate), "clock ID %u", (uint32_t)id);
	return rate;
}

static void *clock_setup(void)
{
	zassert_true(device_is_ready(clk));
	return NULL;
}

ZTEST(qcr373_clock, test_cpu_bus_and_plls)
{
	uint32_t root = get_rate(BFLB_CLKID_CLK_ROOT);
	uint32_t bclk = get_rate(BFLB_CLKID_CLK_BCLK);
	uint32_t hbn_glb = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	uint32_t pll_sel = sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET);
	uint32_t sys_cfg0 = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);

	/* The EVK devicetree selects CPUPLL for AP root and divides CPU by four for BCLK. */
	printk("ROOT=%u BCLK=%u Hz\n", root, bclk);
	zassert_equal(FIELD_GET(HBN_ROOT_CLK_SEL_MSK, hbn_glb), AP_ROOT_PLL_XTAL);
	zassert_equal(FIELD_GET(PDS_REG_PLL_SEL_MSK, pll_sel), QCR373_AP_PLL_SEL_CPUPLL);
	zassert_equal(FIELD_GET(GLB_REG_MAIN_FCLK_DIV_MSK, sys_cfg0), 0U);
	zassert_equal(FIELD_GET(GLB_REG_BCLK_DIV_MSK, sys_cfg0), AP_BCLK_DIV - 1U);
	zassert_within(root, AP_CPU_NOMINAL_HZ, AP_CPU_MARGIN_HZ, "AP root rate %u Hz", root);
	zassert_equal(bclk, root / AP_BCLK_DIV, "AP BCLK divider");
	zassert_equal(get_rate(QCR373_CLK_160M), MHZ(160));
	zassert_equal(clock_control_get_status(clk, (clock_control_subsys_t)QCR373_CLK_CPUPLL),
		      CLOCK_CONTROL_STATUS_ON);
	zassert_equal(clock_control_get_status(clk, (clock_control_subsys_t)QCR373_CLK_WIFIPLL),
		      CLOCK_CONTROL_STATUS_ON);
}

ZTEST(qcr373_clock, test_xtal_and_uart)
{
	uint32_t xtal = get_rate(BFLB_CLKID_CLK_CRYSTAL);
	uint32_t bclk = get_rate(BFLB_CLKID_CLK_BCLK);
	uint32_t uart_cfg0 = sys_read32(GLB_BASE + GLB_UART_CFG0_OFFSET);
	uint32_t uart_mux = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	uint32_t bit_period = sys_read32(DT_REG_ADDR(DT_CHOSEN(zephyr_console)) +
					UART_BIT_PRD_OFFSET);
	uint32_t baud = DT_PROP(DT_CHOSEN(zephyr_console), current_speed);

	printk("XTAL=%u BCLK=%u UART=%u Hz\n", xtal, bclk, bclk / AP_UART_DIV);
	zassert_equal(xtal, AP_XTAL_HZ);
	zassert_equal(uart_mux & (HBN_UART_CLK_SEL_MSK | HBN_UART_CLK_SEL2_MSK), 0U);
	zassert_equal(uart_cfg0 & (GLB_HBN_UART_CLK_SEL_MSK | GLB_HBN_UART_CLK_SEL2_MSK), 0U);
	zassert_equal(FIELD_GET(GLB_UART_CLK_DIV_MSK, uart_cfg0), AP_UART_DIV - 1U);
	zassert_true((uart_cfg0 & GLB_UART_CLK_EN_MSK) != 0U);
	zassert_equal(FIELD_GET(GENMASK(15, 0), bit_period) + 1U,
		      DIV_ROUND_CLOSEST(bclk / AP_UART_DIV, baud));
}

#ifdef CONFIG_XIP
#define FLASH_TEST_WORDS 1024
#define FLASH_TEST_WORD(i, _) \
	((0x9e3779b9U * ((i) + 1U)) ^ (0xa5a55a5aU >> ((i) % 16U)))

static const uint32_t flash_test_pattern[] __aligned(64) = {
	LISTIFY(FLASH_TEST_WORDS, FLASH_TEST_WORD, (,))
};

ZTEST(qcr373_clock, test_xip_flash_reads)
{
	const volatile uint32_t *data = flash_test_pattern;
	const uintptr_t start = DT_REG_ADDR(DT_CHOSEN(zephyr_flash));
	const uintptr_t end = start + DT_REG_SIZE(DT_CHOSEN(zephyr_flash));
	uint32_t sf_cfg0 = sys_read32(GLB_BASE + GLB_SF_CFG0_OFFSET);

	zassert_equal(FIELD_GET(GLB_SF_CLK_SEL_MSK, sf_cfg0), 0U);
	zassert_equal(FIELD_GET(GLB_SF_CLK_SEL2_MSK, sf_cfg0), FLASH_SEL_XTAL);
	zassert_equal(FIELD_GET(GLB_SF_CLK_DIV_MSK, sf_cfg0), 0U);
	zassert_true((sf_cfg0 & GLB_SF_CLK_EN_MSK) != 0U);

	zassert_true((uintptr_t)data >= start &&
		     (uintptr_t)data + sizeof(flash_test_pattern) <= end,
		     "Test pattern must reside in the XIP window");
	for (size_t i = 0; i < ARRAY_SIZE(flash_test_pattern); i++) {
		uint32_t expected = FLASH_TEST_WORD((uint32_t)i, 0);
		uint32_t actual = data[i];

		zassert_equal(actual, expected, "Flash word %u", (uint32_t)i);
	}
}
#endif

ZTEST(qcr373_clock, test_f32k_source)
{
	uint32_t hbn_glb = sys_read32(HBN_BASE + HBN_GLB_OFFSET);

	zassert_equal(FIELD_GET(HBN_F32K_SEL_MSK, hbn_glb), 0U);
}

ZTEST(qcr373_clock, test_i2c0_bus_gate)
{
	clock_control_subsys_t i2c0 = (clock_control_subsys_t)QCR373_CLK_I2C0;
	const uintptr_t cgen = GLB_BASE + GLB_CGEN_CFG1_OFFSET;
	uint32_t initial = sys_read32(cgen);
	enum clock_control_status off_status;
	int off_ret;
	int on_ret;
	uint32_t gated;

	zassert_not_equal(initial & GLB_CGEN_S1A_I2C_MSK, 0U);
	off_ret = clock_control_off(clk, i2c0);
	gated = sys_read32(cgen);
	off_status = clock_control_get_status(clk, i2c0);
	on_ret = clock_control_on(clk, i2c0);

	zassert_ok(off_ret);
	zassert_ok(on_ret);
	zassert_equal(gated, initial & ~GLB_CGEN_S1A_I2C_MSK);
	zassert_equal(sys_read32(cgen), initial);
	zassert_equal(off_status, CLOCK_CONTROL_STATUS_OFF);
	zassert_equal(clock_control_get_status(clk, i2c0), CLOCK_CONTROL_STATUS_ON);
}

ZTEST(qcr373_clock, test_unsupported_clock_queries)
{
	const clock_control_subsys_t cpupll = (clock_control_subsys_t)QCR373_CLK_CPUPLL;
	const clock_control_subsys_t wifipll = (clock_control_subsys_t)QCR373_CLK_WIFIPLL;
	const clock_control_subsys_t f32k = (clock_control_subsys_t)BFLB_CLKID_CLK_F32K;
	uint32_t rate;

	zassert_equal(clock_control_get_rate(clk, cpupll, &rate), -EINVAL);
	zassert_equal(clock_control_get_rate(clk, wifipll, &rate), -EINVAL);
	zassert_equal(clock_control_get_rate(clk, f32k, &rate), -EINVAL);
	zassert_equal(clock_control_get_status(clk, (clock_control_subsys_t)UINTPTR_MAX), -EINVAL);
}

ZTEST(qcr373_clock, test_mtime_divider)
{
	uint32_t div = sys_read32(MCU_MISC_BASE + MCU_MISC_MTIME_DIV_OFFSET) &
		       MCU_MISC_MTIME_DIV_MSK;

	printk("MTIME divider=%u\n", div);
	zassert_equal(div, AP_XTAL_HZ / AP_MTIME_HZ);
	zassert_equal(sys_clock_hw_cycles_per_sec(), AP_MTIME_HZ);
}

ZTEST(qcr373_clock, test_cpu_rate_against_hardware_counter)
{
	uint32_t expected = get_rate(BFLB_CLKID_CLK_ROOT);
	uint32_t start_ticks = k_cycle_get_32();
	uint32_t start_cycles = csr_read(mcycle);

	k_busy_wait(SAMPLE_US);

	/* Unsigned differences handle wrap of the 32-bit counter reads. */
	uint32_t cycles = (uint32_t)csr_read(mcycle) - start_cycles;
	uint32_t ticks = k_cycle_get_32() - start_ticks;

	zassert_true(ticks != 0U, "MTIME must advance");
	uint32_t measured = (uint64_t)cycles * AP_MTIME_HZ / ticks;

	printk("CPU by mcycle/MTIME=%u Hz, driver=%u Hz\n", measured, expected);
	zassert_within(measured, expected, expected / 100U, "measured CPU rate %u Hz", measured);
}

ZTEST_SUITE(qcr373_clock, NULL, clock_setup, NULL, NULL, NULL);
