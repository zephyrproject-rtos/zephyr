/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 *
 * PWM driver for the Rockchip RK3588 "v3" PWM controller.
 *
 * Each devicetree node describes one of the 16 PWM channels (pwm0..pwm15);
 * every channel owns a 0x10 register block with a counter, period, duty and
 * control register. Period and duty are programmed in input clock cycles
 * (the v3 PWM has no prescaler). The CTRL lock bit freezes period/duty while
 * they are updated, so period, duty and polarity take effect together at the
 * next period boundary.
 */

#define DT_DRV_COMPAT rockchip_rk3588_pwm

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/spinlock.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(pwm_rockchip, CONFIG_PWM_LOG_LEVEL);

#define PWM_ROCKCHIP_REG_PERIOD 0x04U
#define PWM_ROCKCHIP_REG_DUTY   0x08U
#define PWM_ROCKCHIP_REG_CTRL   0x0cU

/* PWM_CTRL bits (Rockchip v3 PWM, as used by rk3328/rk3588 in Linux). */
#define PWM_ROCKCHIP_CTRL_ENABLE            BIT(0)
#define PWM_ROCKCHIP_CTRL_CONTINUOUS        BIT(1)
#define PWM_ROCKCHIP_CTRL_DUTY_POSITIVE     BIT(3)
#define PWM_ROCKCHIP_CTRL_INACTIVE_POSITIVE BIT(4)
#define PWM_ROCKCHIP_CTRL_POLARITY_MASK                                                            \
	(PWM_ROCKCHIP_CTRL_DUTY_POSITIVE | PWM_ROCKCHIP_CTRL_INACTIVE_POSITIVE)
#define PWM_ROCKCHIP_CTRL_LOCK        BIT(6)
#define PWM_ROCKCHIP_CTRL_ENABLE_CONF (PWM_ROCKCHIP_CTRL_ENABLE | PWM_ROCKCHIP_CTRL_CONTINUOUS)

struct pwm_rockchip_config {
	DEVICE_MMIO_ROM;
	uint32_t clock_frequency;
	const struct pinctrl_dev_config *pcfg;
};

struct pwm_rockchip_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static inline uint32_t pwm_rockchip_read(const struct device *dev, uint32_t reg)
{
	return sys_read32(DEVICE_MMIO_GET(dev) + reg);
}

static inline void pwm_rockchip_write(const struct device *dev, uint32_t reg, uint32_t value)
{
	sys_write32(value, DEVICE_MMIO_GET(dev) + reg);
}

static int pwm_rockchip_set_cycles(const struct device *dev, uint32_t channel,
				   uint32_t period_cycles, uint32_t pulse_cycles, pwm_flags_t flags)
{
	struct pwm_rockchip_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t ctrl;

	if (channel != 0U) {
		return -EINVAL;
	}

	if (pulse_cycles > period_cycles) {
		return -EINVAL;
	}

	if ((flags & ~PWM_POLARITY_MASK) != 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	ctrl = pwm_rockchip_read(dev, PWM_ROCKCHIP_REG_CTRL);

	/* Apply the requested polarity before either programming or disabling. */
	ctrl &= ~PWM_ROCKCHIP_CTRL_POLARITY_MASK;
	if ((flags & PWM_POLARITY_INVERTED) != 0U) {
		ctrl |= PWM_ROCKCHIP_CTRL_INACTIVE_POSITIVE;
	} else {
		ctrl |= PWM_ROCKCHIP_CTRL_DUTY_POSITIVE;
	}

	/* A zero period disables the channel and holds the inactive level. */
	if (period_cycles == 0U) {
		ctrl &= ~(PWM_ROCKCHIP_CTRL_ENABLE_CONF | PWM_ROCKCHIP_CTRL_LOCK);
		pwm_rockchip_write(dev, PWM_ROCKCHIP_REG_CTRL, ctrl);
		k_spin_unlock(&data->lock, key);
		return 0;
	}

	/*
	 * Lock the period/duty registers while they are updated; releasing the
	 * lock applies period, duty and polarity together at the next period.
	 */
	ctrl |= PWM_ROCKCHIP_CTRL_LOCK;
	pwm_rockchip_write(dev, PWM_ROCKCHIP_REG_CTRL, ctrl);

	pwm_rockchip_write(dev, PWM_ROCKCHIP_REG_PERIOD, period_cycles);
	pwm_rockchip_write(dev, PWM_ROCKCHIP_REG_DUTY, pulse_cycles);

	ctrl &= ~PWM_ROCKCHIP_CTRL_LOCK;
	ctrl |= PWM_ROCKCHIP_CTRL_ENABLE_CONF;
	pwm_rockchip_write(dev, PWM_ROCKCHIP_REG_CTRL, ctrl);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int pwm_rockchip_get_cycles_per_sec(const struct device *dev, uint32_t channel,
					   uint64_t *cycles)
{
	const struct pwm_rockchip_config *cfg = dev->config;

	if (channel != 0U) {
		return -EINVAL;
	}

	*cycles = cfg->clock_frequency;

	return 0;
}

static int pwm_rockchip_init(const struct device *dev)
{
	const struct pwm_rockchip_config *cfg = dev->config;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if ((ret < 0) && (ret != -ENOENT)) {
		LOG_ERR("failed to apply pinctrl state: %d", ret);
		return ret;
	}

	return 0;
}

static DEVICE_API(pwm, pwm_rockchip_api) = {
	.set_cycles = pwm_rockchip_set_cycles,
	.get_cycles_per_sec = pwm_rockchip_get_cycles_per_sec,
};

#define PWM_ROCKCHIP_INIT(n)                                                                       \
	BUILD_ASSERT(DT_INST_REG_SIZE(n) == 0x10U,                                                 \
		     "RK3588 PWM channel register window must be 0x10 bytes");                     \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static struct pwm_rockchip_data pwm_rockchip_data_##n;                                     \
	static const struct pwm_rockchip_config pwm_rockchip_cfg_##n = {                           \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clock_frequency = DT_INST_PROP(n, clock_frequency),                               \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, pwm_rockchip_init, NULL, &pwm_rockchip_data_##n,                  \
			      &pwm_rockchip_cfg_##n, POST_KERNEL, CONFIG_PWM_INIT_PRIORITY,        \
			      &pwm_rockchip_api);

DT_INST_FOREACH_STATUS_OKAY(PWM_ROCKCHIP_INIT)
