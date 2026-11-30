/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT qcom_qcr373_clock_controller

#include <errno.h>

#include <zephyr/arch/common/sys_io.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/qcr373-clock.h>
#include <zephyr/spinlock.h>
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

#define QCR373_ADC_CLOCK        0x110U
#define QCR373_ADC_CLOCK_DIV    GENMASK(5, 0)
#define QCR373_ADC_CLOCK_XCLK   BIT(7)
#define QCR373_ADC_CLOCK_ENABLE BIT(8)
#define QCR373_ADC_BUS_GATE     BIT(2)

#define QCR373_IR_CLOCK_RATE MHZ(2)

struct qcr373_clock_data {
	struct k_spinlock lock;
	uint32_t adc_users;
	uint32_t ir_users;
};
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

static int qcr373_clock_on(const struct device *dev, clock_control_subsys_t sub)
{
	struct qcr373_clock_data *data = dev->data;
	const uintptr_t clock = GLB_BASE + QCR373_ADC_CLOCK;
	const uintptr_t gate = GLB_BASE + GLB_CGEN_CFG1_OFFSET;
	k_spinlock_key_t key;

	if ((uintptr_t)sub == QCR373_CLK_IR) {
		const uintptr_t ir_clock = GLB_BASE + GLB_IR_CFG0_OFFSET;
		uint32_t xclk = qcr373_xclk_rate(sys_read32(HBN_BASE + HBN_GLB_OFFSET));
		uint32_t divider = DIV_ROUND_CLOSEST(xclk, QCR373_IR_CLOCK_RATE);

		if (divider == 0U ||
		    divider - 1U > FIELD_GET(GLB_IR_CLK_DIV_MSK, GLB_IR_CLK_DIV_MSK)) {
			return -EINVAL;
		}

		key = k_spin_lock(&data->lock);
		if (data->ir_users++ == 0U) {
			uint32_t val = sys_read32(ir_clock) & ~GLB_IR_CLK_EN_MSK;

			sys_write32(val, ir_clock);
			val = (val & ~GLB_IR_CLK_DIV_MSK) |
			      FIELD_PREP(GLB_IR_CLK_DIV_MSK, divider - 1U);
			sys_write32(val | GLB_IR_CLK_EN_MSK, ir_clock);
			sys_write32(sys_read32(gate) | GLB_CGEN_S1A_IR_MSK, gate);
		}
		k_spin_unlock(&data->lock, key);
		return 0;
	}

	if ((uintptr_t)sub != QCR373_CLK_ADC) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	if (data->adc_users++ == 0U) {
		uint32_t val = sys_read32(clock) & ~QCR373_ADC_CLOCK_ENABLE;

		sys_write32(val, clock);
		val = (val & ~QCR373_ADC_CLOCK_DIV) | QCR373_ADC_CLOCK_XCLK |
		      FIELD_PREP(QCR373_ADC_CLOCK_DIV, 1U);
		sys_write32(val | QCR373_ADC_CLOCK_ENABLE, clock);
		sys_write32(sys_read32(gate) | QCR373_ADC_BUS_GATE, gate);
	}
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int qcr373_clock_off(const struct device *dev, clock_control_subsys_t sub)
{
	struct qcr373_clock_data *data = dev->data;
	const uintptr_t clock = GLB_BASE + QCR373_ADC_CLOCK;
	k_spinlock_key_t key;

	if ((uintptr_t)sub == QCR373_CLK_IR) {
		const uintptr_t ir_clock = GLB_BASE + GLB_IR_CFG0_OFFSET;

		key = k_spin_lock(&data->lock);
		if (data->ir_users != 0U && --data->ir_users == 0U) {
			/* Leave the peripheral bus gate enabled. */
			sys_write32(sys_read32(ir_clock) & ~GLB_IR_CLK_EN_MSK, ir_clock);
		}
		k_spin_unlock(&data->lock, key);
		return 0;
	}

	if ((uintptr_t)sub != QCR373_CLK_ADC) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	if (data->adc_users != 0U && --data->adc_users == 0U) {
		/* Leave the shared peripheral bus gate enabled. */
		sys_write32(sys_read32(clock) & ~QCR373_ADC_CLOCK_ENABLE, clock);
	}
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int qcr373_clock_get_rate(const struct device *dev, clock_control_subsys_t sub,
				 uint32_t *rate)
{
	ARG_UNUSED(dev);

	if ((uintptr_t)sub == QCR373_CLK_IR) {
		uint32_t val = sys_read32(GLB_BASE + GLB_IR_CFG0_OFFSET);
		uint32_t divider = FIELD_GET(GLB_IR_CLK_DIV_MSK, val) + 1U;

		if ((val & GLB_IR_CLK_EN_MSK) == 0U) {
			return -EAGAIN;
		}
		*rate = qcr373_xclk_rate(sys_read32(HBN_BASE + HBN_GLB_OFFSET)) / divider;
		return 0;
	}

	if ((uintptr_t)sub == QCR373_CLK_ADC) {
		uint32_t val = sys_read32(GLB_BASE + QCR373_ADC_CLOCK);
		uint32_t divider = FIELD_GET(QCR373_ADC_CLOCK_DIV, val) + 1U;

		if ((val & (QCR373_ADC_CLOCK_ENABLE | QCR373_ADC_CLOCK_XCLK)) !=
		    (QCR373_ADC_CLOCK_ENABLE | QCR373_ADC_CLOCK_XCLK)) {
			return -EAGAIN;
		}

		*rate = qcr373_xclk_rate(sys_read32(HBN_BASE + HBN_GLB_OFFSET)) / divider;
		return 0;
	}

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
	.on = qcr373_clock_on,
	.off = qcr373_clock_off,
	.get_rate = qcr373_clock_get_rate,
};

static struct qcr373_clock_data qcr373_clock_data;

DEVICE_DT_INST_DEFINE(0, qcr373_clock_init, NULL, &qcr373_clock_data, NULL, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &qcr373_clock_api);
