/*
 * Copyright (c) 2025 Henrik Brix Andersen <henrik@brixandersen.dk>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT neorv32_pwm

#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include <soc.h>

LOG_MODULE_REGISTER(pwm_neorv32, CONFIG_PWM_LOG_LEVEL);

/* NEORV32 PWM register offsets */
#define NEORV32_PWM_ENABLE     0x00
#define NEORV32_PWM_POLARITY   0x04
#define NEORV32_PWM_CLKPRSC    0x08
#define NEORV32_PWM_MODE       0x0c
#define NEORV32_PWM_CHANNEL(n) (0x80 + 4U * (n))

/* NEORV32 PWM CHANNEL[0..31] register bits */
#define NEORV32_PWM_CHANNEL_CMP GENMASK(15, 0)
#define NEORV32_PWM_CHANNEL_TOP GENMASK(31, 16)

/* Maximum number of PWMs supported */
#define NEORV32_PWM_CHANNELS 32

/* Longest period, since CMP must hold the whole period for a constant active level */
#define NEORV32_PWM_PERIOD_MAX UINT16_MAX

struct neorv32_pwm_config {
	const struct device *syscon;
	mm_reg_t base;
	uint8_t prescaler;
};

struct neorv32_pwm_data {
	struct k_spinlock lock;
};

static inline uint32_t neorv32_pwm_read(const struct device *dev, uint16_t reg)
{
	const struct neorv32_pwm_config *config = dev->config;

	return sys_read32(config->base + reg);
}

static inline void neorv32_pwm_write(const struct device *dev, uint16_t reg, uint32_t val)
{
	const struct neorv32_pwm_config *config = dev->config;

	sys_write32(val, config->base + reg);
}

static int neorv32_pwm_set_cycles(const struct device *dev, uint32_t channel,
				  uint32_t period_cycles, uint32_t pulse_cycles, pwm_flags_t flags)
{
	struct neorv32_pwm_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t polarity;
	uint32_t enable;

	if (channel >= NEORV32_PWM_CHANNELS) {
		LOG_ERR("invalid PWM channel %u", channel);
		return -EINVAL;
	}

	if (period_cycles == 0U || period_cycles > NEORV32_PWM_PERIOD_MAX) {
		LOG_ERR("unsupported period of %u cycles", period_cycles);
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	polarity = neorv32_pwm_read(dev, NEORV32_PWM_POLARITY);
	WRITE_BIT(polarity, channel, (flags & PWM_POLARITY_INVERTED) != 0U);
	neorv32_pwm_write(dev, NEORV32_PWM_POLARITY, polarity);

	/* The output is active while the count, which runs from 0 to TOP, is less than CMP */
	neorv32_pwm_write(dev, NEORV32_PWM_CHANNEL(channel),
			  FIELD_PREP(NEORV32_PWM_CHANNEL_TOP, period_cycles - 1U) |
				  FIELD_PREP(NEORV32_PWM_CHANNEL_CMP, pulse_cycles));

	enable = neorv32_pwm_read(dev, NEORV32_PWM_ENABLE);
	enable |= BIT(channel);
	neorv32_pwm_write(dev, NEORV32_PWM_ENABLE, enable);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int neorv32_pwm_get_cycles_per_sec(const struct device *dev, uint32_t channel,
					  uint64_t *cycles)
{
	static const uint16_t prescalers[] = {2U, 4U, 8U, 64U, 128U, 1024U, 2048U, 4096U};
	const struct neorv32_pwm_config *config = dev->config;
	uint32_t clk;
	int err;

	if (channel >= NEORV32_PWM_CHANNELS) {
		LOG_ERR("invalid PWM channel %u", channel);
		return -EINVAL;
	}

	err = syscon_read_reg(config->syscon, NEORV32_SYSINFO_CLK, &clk);
	if (err < 0) {
		LOG_ERR("failed to determine clock rate (err %d)", err);
		return -EIO;
	}

	*cycles = clk / prescalers[config->prescaler];

	return 0;
}

static int neorv32_pwm_init(const struct device *dev)
{
	const struct neorv32_pwm_config *config = dev->config;
	uint32_t features;
	int err;

	if (!device_is_ready(config->syscon)) {
		LOG_ERR("syscon device not ready");
		return -EINVAL;
	}

	err = syscon_read_reg(config->syscon, NEORV32_SYSINFO_SOC, &features);
	if (err < 0) {
		LOG_ERR("failed to determine implemented features (err %d)", err);
		return -EIO;
	}

	if ((features & NEORV32_SYSINFO_SOC_IO_PWM) == 0) {
		LOG_ERR("neorv32 pwm not supported");
		return -ENODEV;
	}

	/* Disable all channels, select fast PWM mode, set prescaler */
	neorv32_pwm_write(dev, NEORV32_PWM_ENABLE, 0U);
	neorv32_pwm_write(dev, NEORV32_PWM_MODE, 0U);
	neorv32_pwm_write(dev, NEORV32_PWM_CLKPRSC, config->prescaler);

	return 0;
}

static DEVICE_API(pwm, neorv32_pwm_driver_api) = {
	.set_cycles = neorv32_pwm_set_cycles,
	.get_cycles_per_sec = neorv32_pwm_get_cycles_per_sec,
};

#define NEORV32_PWM_INIT(n)                                                                        \
	static struct neorv32_pwm_data neorv32_pwm_##n##_data;                                     \
                                                                                                   \
	static const struct neorv32_pwm_config neorv32_pwm_##n##_config = {                        \
		.syscon = DEVICE_DT_GET(DT_INST_PHANDLE(n, syscon)),                               \
		.base = DT_INST_REG_ADDR(n),                                                       \
		.prescaler = DT_INST_ENUM_IDX(n, prescaler),                                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, neorv32_pwm_init, NULL, &neorv32_pwm_##n##_data,                  \
			      &neorv32_pwm_##n##_config, POST_KERNEL, CONFIG_PWM_INIT_PRIORITY,    \
			      &neorv32_pwm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(NEORV32_PWM_INIT)
