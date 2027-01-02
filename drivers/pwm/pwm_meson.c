/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12_pwm_v2

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define PWM_DUTY(ch)         ((mm_reg_t)4U * (ch))
#define PWM_MISC             0x08U
#define PWM_BLINK            0x1cU
#define PWM_BLINK_ENABLE(ch) (1U << (8U + (ch)))

#define PWM_ENABLE(ch)       (1U << (ch))
#define PWM_CLK_SEL(ch)      (0x3U << (4U + (2U * (ch))))
#define PWM_DIV_SHIFT(ch)    (8U + (8U * (ch)))
#define PWM_DIV_MASK(ch)     (0x7fU << PWM_DIV_SHIFT(ch))
#define PWM_CLK_ENABLE(ch)   (1U << (15U + (8U * (ch))))
#define PWM_SECOND_TIMER(ch) (1U << (25U - (ch)))
#define PWM_INVERT(ch)       (1U << (26U + (ch)))
#define PWM_CONSTANT(ch)     (1U << (28U + (ch)))
#define PWM_HIZ(ch)          (1U << (30U + (ch)))

#define PWM_CHANNELS  2U
#define PWM_XTAL_HZ   24000000U
#define PWM_MAX_DIV   128U
#define PWM_MAX_TICKS 65536U

struct meson_pwm_config {
	DEVICE_MMIO_ROM;
	const struct pinctrl_dev_config *pincfg;
};

struct meson_pwm_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static int meson_pwm_set_cycles(const struct device *dev, uint32_t channel, uint32_t period,
				uint32_t pulse, pwm_flags_t flags)
{
	struct meson_pwm_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t high;
	uint32_t low;
	uint32_t divider = 1U;
	uint32_t ctrl;
	uint32_t mask;
	k_spinlock_key_t key;

	if ((channel >= PWM_CHANNELS) || (pulse > period)) {
		return -EINVAL;
	}

	if ((flags != (pwm_flags_t)PWM_POLARITY_NORMAL) &&
	    (flags != (pwm_flags_t)PWM_POLARITY_INVERTED)) {
		return -ENOTSUP;
	}

	low = period - pulse;
	ctrl = PWM_ENABLE(channel) | PWM_CLK_ENABLE(channel);
	if ((pulse == 0U) || (pulse == period)) {
		/* Keep equivalent levels identical across polarity changes. */
		high = ((pulse != 0U) != (flags == (pwm_flags_t)PWM_POLARITY_INVERTED)) ? 1U : 0U;
		low = 1U - high;
		ctrl |= PWM_CONSTANT(channel);
	} else {
		/* Choose the smallest divider that fits both 16-bit phase counters. */
		uint32_t longest = MAX(pulse, low);
		uint32_t ticks;

		if (longest > (PWM_MAX_DIV * PWM_MAX_TICKS)) {
			return -ENOTSUP;
		}

		divider = DIV_ROUND_UP(longest, PWM_MAX_TICKS);
		ticks = DIV_ROUND_CLOSEST(period, divider);
		/* Round the shorter phase first so a half tick always becomes one tick. */
		if (pulse <= low) {
			high = DIV_ROUND_CLOSEST(pulse, divider);
			low = ticks - high;
		} else {
			low = DIV_ROUND_CLOSEST(low, divider);
			high = ticks - low;
		}
		if ((high == 0U) || (low == 0U)) {
			return -ENOTSUP;
		}

		/* Each phase counts down through zero. */
		high--;
		low--;
		if (flags == (pwm_flags_t)PWM_POLARITY_INVERTED) {
			ctrl |= PWM_INVERT(channel);
		}
	}

	/* Clock input zero is the crystal. The divider encodes N - 1. */
	ctrl |= (divider - 1U) << PWM_DIV_SHIFT(channel);
	mask = PWM_CLK_SEL(channel) | PWM_DIV_MASK(channel) | PWM_SECOND_TIMER(channel) |
	       PWM_INVERT(channel) | PWM_CONSTANT(channel) | PWM_HIZ(channel);

	/* The other output may supply a clock or control a voltage regulator. */
	key = k_spin_lock(&data->lock);
	sys_write32(sys_read32(base + PWM_BLINK) & ~PWM_BLINK_ENABLE(channel), base + PWM_BLINK);
	/* Duty and constant mode take effect separately, so a mode change can glitch. */
	sys_write32((high << 16U) | low, base + PWM_DUTY(channel));
	sys_write32((sys_read32(base + PWM_MISC) & ~mask) | ctrl, base + PWM_MISC);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int meson_pwm_get_cycles_per_sec(const struct device *dev, uint32_t channel,
					uint64_t *cycles)
{
	ARG_UNUSED(dev);

	if ((channel >= PWM_CHANNELS) || (cycles == NULL)) {
		return -EINVAL;
	}

	*cycles = PWM_XTAL_HZ;

	return 0;
}

static int meson_pwm_init(const struct device *dev)
{
	const struct meson_pwm_config *config = dev->config;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return pinctrl_apply_state(config->pincfg, PINCTRL_STATE_DEFAULT);
}

static DEVICE_API(pwm, meson_pwm_api) = {
	.set_cycles = meson_pwm_set_cycles,
	.get_cycles_per_sec = meson_pwm_get_cycles_per_sec,
};

#define MESON_PWM_XTAL(n) DT_INST_CLOCKS_CTLR_BY_IDX(n, 0)
#define MESON_PWM_RATE(n) DT_PROP_OR(MESON_PWM_XTAL(n), clock_frequency, 0)

#define MESON_PWM_DEVICE(n)                                                                        \
	BUILD_ASSERT((size_t)DT_INST_REG_SIZE(n) >= ((size_t)PWM_BLINK + (size_t)4U),              \
		     "Meson PWM register range is too small");                                     \
	BUILD_ASSERT((DT_NODE_HAS_COMPAT(MESON_PWM_XTAL(n), fixed_clock) != 0) &&                  \
			     (DT_NODE_HAS_STATUS_OKAY(MESON_PWM_XTAL(n)) != 0) &&                  \
			     (MESON_PWM_RATE(n) == PWM_XTAL_HZ),                                   \
		     "Meson PWM requires a fixed 24 MHz crystal clock at input 0");                \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static const struct meson_pwm_config meson_pwm_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.pincfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                       \
	};                                                                                         \
	static struct meson_pwm_data meson_pwm_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, meson_pwm_init, NULL, &meson_pwm_data_##n, &meson_pwm_config_##n, \
			      POST_KERNEL, CONFIG_PWM_INIT_PRIORITY, &meson_pwm_api);

#define MESON_PWM_DEFAULT_FIRST(n)                                                                 \
	COND_CODE_1(DT_INST_PINCTRL_HAS_NAME(n, default),                                         \
		    (IS_EQ(DT_INST_PINCTRL_NAME_TO_IDX(n, default), 0)), (0))

#define MESON_PWM_DEFINE(n)                                                                        \
	COND_CODE_1(MESON_PWM_DEFAULT_FIRST(n), (MESON_PWM_DEVICE(n)),                            \
		    (BUILD_ASSERT(0, DT_NODE_PATH(DT_DRV_INST(n))                                \
				  " requires default as the first pinctrl state");))

DT_INST_FOREACH_STATUS_OKAY(MESON_PWM_DEFINE)
