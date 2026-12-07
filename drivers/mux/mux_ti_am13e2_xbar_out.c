/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared GSEL mux engine for TI AM13E2 Output XBAR and PWM XBAR.
 * Both blocks use the same register layout (8 outputs, G0SEL/G1SEL,
 * stride 0x40). Instantiated once per compatible via DT_DRV_COMPAT.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_SYSCON)
#include <zephyr/drivers/syscon.h>
#include <soc.h>

#define AM13E2_XBAR_SYSCTL_PWREN_KEY (0x26U << 24)
#endif

LOG_MODULE_REGISTER(mux_ti_am13e2_xbar, CONFIG_MUX_LOG_LEVEL);

/*
 * Packed control cell layout is identical for Output and PWM XBAR:
 *   bits[4:0]  source bit within GxSEL
 *   bit[5]     group (0=G0SEL, 1=G1SEL)
 *   bits[8:6]  output / trip index (0-7)
 */
#define AM13E2_XBAR_BIT_SHIFT   0
#define AM13E2_XBAR_BIT_MASK    0x1F
#define AM13E2_XBAR_GROUP_SHIFT 5
#define AM13E2_XBAR_GROUP_MASK  0x1
#define AM13E2_XBAR_IDX_SHIFT   6
#define AM13E2_XBAR_IDX_MASK    0x7

#define AM13E2_XBAR_GROUP_G0 0
#define AM13E2_XBAR_GROUP_G1 1

#define AM13E2_XBAR_CTRL_IDX(ctrl)                                                                 \
	(((ctrl) >> AM13E2_XBAR_IDX_SHIFT) & AM13E2_XBAR_IDX_MASK)
#define AM13E2_XBAR_CTRL_GROUP(ctrl)                                                               \
	(((ctrl) >> AM13E2_XBAR_GROUP_SHIFT) & AM13E2_XBAR_GROUP_MASK)
#define AM13E2_XBAR_CTRL_BIT(ctrl)                                                                 \
	(((ctrl) >> AM13E2_XBAR_BIT_SHIFT) & AM13E2_XBAR_BIT_MASK)

#define AM13E2_XBAR_NUM_OUTPUTS  8U
#define AM13E2_XBAR_STRIDE       0x40U
#define AM13E2_XBAR_G0SEL_OFFSET 0x100U
#define AM13E2_XBAR_G1SEL_OFFSET 0x104U

#define AM13E2_XBAR_GSEL_ADDR(base, idx, group)                                                    \
	((base) +                                                                                  \
	 ((group) == AM13E2_XBAR_GROUP_G0 ? AM13E2_XBAR_G0SEL_OFFSET                               \
					  : AM13E2_XBAR_G1SEL_OFFSET) +                            \
	 ((idx) * AM13E2_XBAR_STRIDE))

struct am13e2_xbar_config {
	DEVICE_MMIO_ROM;
#if defined(CONFIG_SYSCON)
	const struct device *pwren_syscon;
	uint32_t pwren_offset;
	uint8_t pwren_bit;
	bool has_pwren;
#endif
};

struct am13e2_xbar_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static int am13e2_xbar_set(const struct device *dev, const struct mux_control *control,
			   uint32_t state)
{
	struct am13e2_xbar_data *data = dev->data;
	uint32_t base = DEVICE_MMIO_GET(dev);
	uint32_t ctrl = control->cells[0];
	uint32_t idx = AM13E2_XBAR_CTRL_IDX(ctrl);
	uint32_t group = AM13E2_XBAR_CTRL_GROUP(ctrl);
	uint32_t bit = AM13E2_XBAR_CTRL_BIT(ctrl);
	uint32_t addr;
	uint32_t reg_val;

	if (idx >= AM13E2_XBAR_NUM_OUTPUTS) {
		LOG_ERR("xbar index %u out of range", idx);
		return -EINVAL;
	}

	if (state > 1U) {
		LOG_ERR("xbar state %u must be 0 or 1", state);
		return -EINVAL;
	}

	addr = AM13E2_XBAR_GSEL_ADDR(base, idx, group);

	K_SPINLOCK(&data->lock) {
		reg_val = sys_read32(addr);

		if (state == 1U) {
			reg_val |= BIT(bit);
		} else {
			reg_val &= ~BIT(bit);
		}

		sys_write32(reg_val, addr);
	}

	LOG_DBG("xbar %u group %u bit %u -> %u", idx, group, bit, state);

	return 0;
}

static int am13e2_xbar_get_state(const struct device *dev, const struct mux_control *control,
				 uint32_t *state)
{
	uint32_t base = DEVICE_MMIO_GET(dev);
	uint32_t ctrl = control->cells[0];
	uint32_t idx = AM13E2_XBAR_CTRL_IDX(ctrl);
	uint32_t group = AM13E2_XBAR_CTRL_GROUP(ctrl);
	uint32_t bit = AM13E2_XBAR_CTRL_BIT(ctrl);
	uint32_t addr;

	if (idx >= AM13E2_XBAR_NUM_OUTPUTS) {
		LOG_ERR("xbar index %u out of range", idx);
		return -EINVAL;
	}

	addr = AM13E2_XBAR_GSEL_ADDR(base, idx, group);
	*state = (sys_read32(addr) >> bit) & 1U;

	return 0;
}

static int am13e2_xbar_disconnect(const struct device *dev, const struct mux_control *control)
{
	struct am13e2_xbar_data *data = dev->data;
	uint32_t base = DEVICE_MMIO_GET(dev);
	uint32_t ctrl = control->cells[0];
	uint32_t idx = AM13E2_XBAR_CTRL_IDX(ctrl);

	if (idx >= AM13E2_XBAR_NUM_OUTPUTS) {
		LOG_ERR("xbar index %u out of range", idx);
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		sys_write32(0U, AM13E2_XBAR_GSEL_ADDR(base, idx, AM13E2_XBAR_GROUP_G0));
		sys_write32(0U, AM13E2_XBAR_GSEL_ADDR(base, idx, AM13E2_XBAR_GROUP_G1));
	}

	LOG_DBG("xbar %u disconnected (all sources cleared)", idx);

	return 0;
}

static DEVICE_API(mux_control, am13e2_xbar_api) = {
	.set = am13e2_xbar_set,
	.get_state = am13e2_xbar_get_state,
	.disconnect = am13e2_xbar_disconnect,
};

#if defined(CONFIG_SYSCON)
static int am13e2_xbar_pwren_enable(const struct am13e2_xbar_config *cfg)
{
	uint32_t bit;
	uint32_t mask;
	int ret;

	if (!cfg->has_pwren) {
		return 0;
	}

	if (!device_is_ready(cfg->pwren_syscon)) {
		LOG_ERR("SYSCTL (pwren) device not ready");
		return -ENODEV;
	}

	bit = BIT(cfg->pwren_bit);
	mask = bit | AM13E2_XBAR_SYSCTL_PWREN_KEY;
	ret = syscon_update_bits(cfg->pwren_syscon, cfg->pwren_offset, mask, mask);
	if (ret < 0) {
		LOG_ERR("failed to set SYSCTL PWREN bit %u: %d", cfg->pwren_bit, ret);
		return ret;
	}

	msp_delay_peripheral_startup();

	return 0;
}
#endif

static int am13e2_xbar_init(const struct device *dev)
{
#if defined(CONFIG_SYSCON)
	const struct am13e2_xbar_config *cfg = dev->config;
	int ret;

	ret = am13e2_xbar_pwren_enable(cfg);
	if (ret < 0) {
		return ret;
	}
#else
	ARG_UNUSED(dev);
#endif

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	return 0;
}

/* Unique static names when both Output and PWM XBAR instances are enabled. */
#define AM13E2_XBAR_CFG_NAME(n)  UTIL_CAT(UTIL_CAT(am13e2_xbar_cfg_, DT_DRV_COMPAT), UTIL_CAT(_, n))
#define AM13E2_XBAR_DATA_NAME(n)                                                                   \
	UTIL_CAT(UTIL_CAT(am13e2_xbar_data_, DT_DRV_COMPAT), UTIL_CAT(_, n))

#define AM13E2_XBAR_PWREN_INIT(n)                                                                  \
	IF_ENABLED(CONFIG_SYSCON,                                                                  \
		   (COND_CODE_1(DT_INST_NODE_HAS_PROP(n, ti_pwren),                               \
				(.has_pwren = true,                                               \
				 .pwren_syscon = DEVICE_DT_GET(DT_INST_PHANDLE(n, ti_pwren)),     \
				 .pwren_offset = DT_INST_PHA(n, ti_pwren, offset),                \
				 .pwren_bit = DT_INST_PHA(n, ti_pwren, bit),),                    \
				(.has_pwren = false,))))

#define MUX_TI_AM13E2_XBAR_INIT(n)                                                                 \
	static const struct am13e2_xbar_config AM13E2_XBAR_CFG_NAME(n) = {                     \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		AM13E2_XBAR_PWREN_INIT(n)                                                          \
	};                                                                                         \
	static struct am13e2_xbar_data AM13E2_XBAR_DATA_NAME(n);                                   \
	DEVICE_DT_INST_DEFINE(n, am13e2_xbar_init, NULL, &AM13E2_XBAR_DATA_NAME(n),                \
			      &AM13E2_XBAR_CFG_NAME(n), POST_KERNEL, CONFIG_MUX_INIT_PRIORITY,    \
			      &am13e2_xbar_api);

#ifdef CONFIG_MUX_TI_AM13E2_XBAR_OUT
#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_am13e2_xbar_out
DT_INST_FOREACH_STATUS_OKAY(MUX_TI_AM13E2_XBAR_INIT)
#endif /* CONFIG_MUX_TI_AM13E2_XBAR_OUT */

#ifdef CONFIG_MUX_TI_AM13E2_XBAR_PWM
#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_am13e2_xbar_pwm
DT_INST_FOREACH_STATUS_OKAY(MUX_TI_AM13E2_XBAR_INIT)
#endif /* CONFIG_MUX_TI_AM13E2_XBAR_PWM */
