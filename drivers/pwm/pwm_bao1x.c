/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_pwm

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define PWM_NUM_TIMERS         4U
#define PWM_CHANNELS_PER_TIMER 4U

/* The registers of a timer, and of one of its channels */
#define PWM_CMD(t)      ((0x40U * (t)) + 0x00U)
#define PWM_CFG(t)      ((0x40U * (t)) + 0x04U)
#define PWM_TH(t)       ((0x40U * (t)) + 0x08U)
#define PWM_CH_TH(t, c) ((0x40U * (t)) + 0x0cU + (4U * (c)))
/* The timers whose clocks run */
#define PWM_CG          0x104U

/* A stopped timer takes its registers and counts from the start */
#define PWM_CMD_START  BIT(0)
#define PWM_CMD_STOP   BIT(1)
/* The timer takes its thresholds at the end of its period */
#define PWM_CMD_UPDATE BIT(2)
/* The count goes to the start, and the outputs low */
#define PWM_CMD_RESET  BIT(3)

/* The count goes back to the start after the end, in place of counting down */
#define PWM_CFG_SAWTOOTH BIT(12)
/* The count advances once every PRESC + 1 cycles of the clock */
#define PWM_CFG_PRESC    GENMASK(23, 16)

/* The count runs from the start to the end, both included */
#define PWM_TH_START GENMASK(15, 0)
#define PWM_TH_END   GENMASK(31, 16)

#define PWM_CH_TH_TH   GENMASK(15, 0)
/* What the output does when the count leaves the threshold, and the end of the period */
#define PWM_CH_TH_MODE GENMASK(18, 16)

#define PWM_MODE_SET       0U
#define PWM_MODE_SET_CLEAR 2U
#define PWM_MODE_CLEAR     4U
#define PWM_MODE_CLEAR_SET 6U

#define PWM_MAX_COUNTS    65536U
#define PWM_MAX_PRESCALER 256U

struct bao1x_pwm_config {
	DEVICE_MMIO_ROM;
	const struct pinctrl_dev_config *pcfg;
	uint32_t clock_frequency;
};

struct bao1x_pwm_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	/* The timers that count */
	uint8_t running;
};

static int bao1x_pwm_set_cycles(const struct device *dev, uint32_t channel, uint32_t period_cycles,
				uint32_t pulse_cycles, pwm_flags_t flags)
{
	struct bao1x_pwm_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t timer = channel / PWM_CHANNELS_PER_TIMER;
	uint32_t output = channel % PWM_CHANNELS_PER_TIMER;
	bool inverted = (flags & PWM_POLARITY_MASK) == PWM_POLARITY_INVERTED;
	k_spinlock_key_t key;
	uint32_t prescaler;
	uint32_t counts;
	uint32_t pulse;
	uint32_t mode;
	uint32_t cfg;
	uint32_t th;

	if (timer >= PWM_NUM_TIMERS) {
		return -EINVAL;
	}

	if (period_cycles == 0U) {
		return -EINVAL;
	}

	/* The count has 16 bits, so longer periods count every few cycles */
	prescaler = DIV_ROUND_UP(period_cycles, PWM_MAX_COUNTS);
	if (prescaler > PWM_MAX_PRESCALER) {
		return -ENOTSUP;
	}

	counts = period_cycles / prescaler;
	pulse = MIN(pulse_cycles / prescaler, counts);

	/*
	 * The output changes after the count at the threshold, and again after the
	 * last count of the period, unless that is the same count. A pulse of none or
	 * all of the period is an output that only ever goes one way.
	 */
	if (pulse == 0U) {
		mode = inverted ? PWM_MODE_SET : PWM_MODE_CLEAR;
	} else if (pulse == counts) {
		mode = inverted ? PWM_MODE_CLEAR : PWM_MODE_SET;
		pulse = 0U;
	} else {
		mode = inverted ? PWM_MODE_SET_CLEAR : PWM_MODE_CLEAR_SET;
		pulse -= 1U;
	}

	cfg = PWM_CFG_SAWTOOTH | FIELD_PREP(PWM_CFG_PRESC, prescaler - 1U);
	th = FIELD_PREP(PWM_TH_END, counts - 1U);

	key = k_spin_lock(&data->lock);

	sys_write32(FIELD_PREP(PWM_CH_TH_MODE, mode) | FIELD_PREP(PWM_CH_TH_TH, pulse),
		    base + PWM_CH_TH(timer, output));

	if ((data->running & BIT(timer)) == 0U) {
		sys_write32(sys_read32(base + PWM_CG) | BIT(timer), base + PWM_CG);
		sys_write32(cfg, base + PWM_CFG(timer));
		sys_write32(th, base + PWM_TH(timer));
		sys_write32(PWM_CMD_START, base + PWM_CMD(timer));
		data->running |= BIT(timer);
	} else if (sys_read32(base + PWM_CFG(timer)) != cfg) {
		/*
		 * The four channels of a timer have one period. A running timer does not
		 * take a new end of its period along with a new prescaler, so it stops
		 * for them and counts from the start again.
		 */
		sys_write32(PWM_CMD_STOP, base + PWM_CMD(timer));
		sys_write32(cfg, base + PWM_CFG(timer));
		sys_write32(th, base + PWM_TH(timer));
		sys_write32(PWM_CMD_RESET, base + PWM_CMD(timer));
		sys_write32(PWM_CMD_START, base + PWM_CMD(timer));
	} else if (sys_read32(base + PWM_TH(timer)) != th) {
		sys_write32(th, base + PWM_TH(timer));
		sys_write32(PWM_CMD_UPDATE, base + PWM_CMD(timer));
	} else {
		/* A running timer takes the threshold of a channel at its next count */
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_pwm_get_cycles_per_sec(const struct device *dev, uint32_t channel,
					uint64_t *cycles)
{
	const struct bao1x_pwm_config *cfg = dev->config;

	if (channel >= (PWM_NUM_TIMERS * PWM_CHANNELS_PER_TIMER)) {
		return -EINVAL;
	}

	*cycles = cfg->clock_frequency;

	return 0;
}

static int bao1x_pwm_init(const struct device *dev)
{
	const struct bao1x_pwm_config *cfg = dev->config;
	mm_reg_t base;
	int ret;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);

	/* A timer takes commands while its clock runs */
	sys_write32(BIT_MASK(PWM_NUM_TIMERS), base + PWM_CG);

	for (uint32_t timer = 0; timer < PWM_NUM_TIMERS; timer++) {
		sys_write32(PWM_CMD_STOP | PWM_CMD_RESET, base + PWM_CMD(timer));

		/* An output with the registers as they are after reset would go high */
		for (uint32_t output = 0; output < PWM_CHANNELS_PER_TIMER; output++) {
			sys_write32(FIELD_PREP(PWM_CH_TH_MODE, PWM_MODE_CLEAR),
				    base + PWM_CH_TH(timer, output));
		}
	}

	sys_write32(0, base + PWM_CG);

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if ((ret < 0) && (ret != -ENOENT)) {
		return ret;
	}

	return 0;
}

static DEVICE_API(pwm, bao1x_pwm_api) = {
	.set_cycles = bao1x_pwm_set_cycles,
	.get_cycles_per_sec = bao1x_pwm_get_cycles_per_sec,
};

#define BAO1X_PWM_INIT(n)                                                                          \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
                                                                                                   \
	static struct bao1x_pwm_data bao1x_pwm_data_##n;                                           \
                                                                                                   \
	static const struct bao1x_pwm_config bao1x_pwm_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.clock_frequency = DT_INST_PROP(n, clock_frequency),                               \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, bao1x_pwm_init, NULL, &bao1x_pwm_data_##n, &bao1x_pwm_config_##n, \
			      POST_KERNEL, CONFIG_PWM_INIT_PRIORITY, &bao1x_pwm_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_PWM_INIT)
