/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT qcom_qcr373_clock_controller

#include <errno.h>

#include <zephyr/arch/common/sys_io.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/bflb_clock_common.h>
#include <zephyr/sys/util.h>

#include <bflb_soc.h>
#include <glb_reg.h>
#include <hbn_reg.h>
#include <pds_reg.h>

#define QCR373_MTIME_DIV_OFFSET 0x104U
#define QCR373_MTIME_DIV_MASK GENMASK(15, 0)
#define QCR373_XCLK_XTAL BIT(0)
#define QCR373_ROOT_CLK_PLL BIT(1)
#define QCR373_CPUPLL_ANA_CTRL_OFFSET 0x7d0
#define QCR373_CPUPLL_SDM1_OFFSET 0x7dc
#define QCR373_CPUPLL_REFDIV_MASK GENMASK(23, 20)
#define QCR373_CPUPLL_SDM_MASK GENMASK(18, 0)
#define QCR373_CPUPLL_SDM_SCALE 2048U

static uint32_t qcr373_xclk_rate(uint32_t hbn_glb)
{
	return (hbn_glb & QCR373_XCLK_XTAL) != 0U
		       ? DT_PROP(DT_INST_CLOCKS_CTLR(0), clock_frequency)
		       : BFLB_RC32M_FREQUENCY;
}

static uint32_t qcr373_bclk_rate(uint32_t hbn_glb)
{
	uint32_t rate = qcr373_xclk_rate(hbn_glb);
	uint32_t sys_cfg = sys_read32(GLB_BASE + GLB_SYS_CFG0_OFFSET);

	if ((hbn_glb & QCR373_ROOT_CLK_PLL) != 0U) {
		uint32_t sel = FIELD_GET(PDS_REG_PLL_SEL_MSK,
					 sys_read32(PDS_BASE + PDS_CPU_CORE_CFG1_OFFSET));

		if (sel <= 1U) {
			uint32_t refdiv = FIELD_GET(QCR373_CPUPLL_REFDIV_MASK,
				sys_read32(CCI_BASE + QCR373_CPUPLL_ANA_CTRL_OFFSET));
			uint32_t sdm = FIELD_GET(QCR373_CPUPLL_SDM_MASK,
				sys_read32(CCI_BASE + QCR373_CPUPLL_SDM1_OFFSET));
			uint32_t pll_div = sel == 0U ? 1U : 3U;

			if (refdiv == 0U) {
				return 0U;
			}
			rate = (uint32_t)((uint64_t)DT_PROP(DT_INST_CLOCKS_CTLR(0), clock_frequency) *
					  sdm /
					  (QCR373_CPUPLL_SDM_SCALE * refdiv * pll_div));
		} else {
			rate = sel == 2U ? 480000000U : 320000000U;
		}
	}

	rate /= FIELD_GET(GLB_REG_HCLK_DIV_MSK, sys_cfg) + 1U;
	return rate / (FIELD_GET(GLB_REG_BCLK_DIV_MSK, sys_cfg) + 1U);
}

static int qcr373_clock_get_rate(const struct device *dev, clock_control_subsys_t sub,
				 uint32_t *rate)
{
	ARG_UNUSED(dev);

	if ((uintptr_t)sub != BFLB_CLKID_CLK_BCLK) {
		return -ENOTSUP;
	}

	*rate = qcr373_bclk_rate(sys_read32(HBN_BASE + HBN_GLB_OFFSET));
	return *rate == 0U ? -EAGAIN : 0;
}

BUILD_ASSERT(DT_PROP(DT_PATH(cpus), timebase_frequency) > 0,
	     "Machine timer frequency must be positive");

#ifdef CONFIG_RISCV_MACHINE_TIMER
BUILD_ASSERT(CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC == DT_PROP(DT_PATH(cpus), timebase_frequency),
	     "System clock frequency must match the devicetree timebase-frequency");
#endif

static int qcr373_clock_init(const struct device *dev)
{
	const uintptr_t mtimer_div = MCU_MISC_BASE + QCR373_MTIME_DIV_OFFSET;
	const uint32_t target = DT_PROP(DT_PATH(cpus), timebase_frequency);
	uint32_t hbn_glb = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	uint32_t rate = qcr373_xclk_rate(hbn_glb);
	uint32_t divider = rate / target;
	uint32_t val;

	ARG_UNUSED(dev);

	if (divider == 0U || divider > QCR373_MTIME_DIV_MASK || (rate % target) != 0U) {
		return -EINVAL;
	}

	/* The AP timer encodes the divider directly. */
	val = sys_read32(mtimer_div) & ~QCR373_MTIME_DIV_MASK;
	sys_write32(val | FIELD_PREP(QCR373_MTIME_DIV_MASK, divider), mtimer_div);

	return 0;
}

static DEVICE_API(clock_control, qcr373_clock_api) = {
	.get_rate = qcr373_clock_get_rate,
};

DEVICE_DT_INST_DEFINE(0, qcr373_clock_init, NULL, NULL, NULL, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &qcr373_clock_api);
