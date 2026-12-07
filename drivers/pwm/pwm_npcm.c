/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_pwm

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/dt-bindings/pwm/npcm_pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(pwm_npcm, CONFIG_PWM_LOG_LEVEL);

/* PWM registers, offsets from the module base */
#define NPCM_PRSC     0x00U /* Clock prescaler, divides the input clock by PRSC + 1 */
#define NPCM_CTR      0x02U /* Cycle time, the period is CTR + 1 prescaled clocks */
#define NPCM_PWMCTL   0x04U /* Control */
#define NPCM_DCR      0x06U /* Duty cycle, the pulse is DCR + 1 prescaled clocks */
#define NPCM_PWMCTLEX 0x0CU /* Extended control */

/*
 * Heartbeat registers, accessible while HBNK_SEL is set. CTR and DCR then hold the cycle
 * time and the maximum duty cycle of the rise part.
 */
#define NPCM_N_STEP_RS 0x05U /* Number of steps for rise duty cycle */
#define NPCM_CTR_FL    0x08U /* Cycle time for fall duty cycle */
#define NPCM_MAX_DC_FL 0x0AU /* Maximum duty cycle fall */
#define NPCM_N_STEP_FL 0x0DU /* Number of steps for fall duty cycle */
#define NPCM_EXT_ON    0x0EU /* Extend ON time */
#define NPCM_EXT_OFF   0x0FU /* Extend OFF time */

/* PWMCTL fields */
#define NPCM_PWMCTL_INVP      0             /* Inverted output */
#define NPCM_PWMCTL_CKSEL     1             /* Input clock: 0 APB2 clock, 1 32 kHz LFCLK */
#define NPCM_PWMCTL_HB_DC_CTL GENMASK(3, 2) /* Heartbeat mode, 0 is normal operation */
#define NPCM_PWMCTL_SYNC      4             /* Operation synchronization */
#define NPCM_PWMCTL_HBNK_SEL  6             /* Heartbeat register bank select */
#define NPCM_PWMCTL_PWR       7             /* Module enable */

/* PWMCTLEX fields */
#define NPCM_PWMCTLEX_FCK_SEL GENMASK(5, 4) /* 0 selects the clock chosen by CKSEL */

/* 16-bit period cycles/prescaler in NPCM PWM modules */
#define NPCM_PWM_MAX_PRESCALER     (1UL << 16)
#define NPCM_PWM_MAX_PERIOD_CYCLES (1UL << 16)

#define NPCM_PWM_LFCLK 32768U

/* PWM heart-beat mode selection */
#define NPCM_PWM_HBM_NORMAL   0U
#define NPCM_PWM_HBM_VISUAL   1U
#define NPCM_PWM_HBM_STANDARD 2U

struct pwm_npcm_config {
	mm_reg_t base;
	const struct device *clk_dev;
	uint32_t clk_id;
	const struct pinctrl_dev_config *pcfg;
};

struct pwm_npcm_data {
	uint32_t cycles_per_sec;
};

struct pwm_hb_config {
	uint32_t prsc;
	uint32_t ctr;
	uint32_t n_step_rs;
	uint32_t dcr;
	uint32_t ctr_fl;
	uint32_t max_dc_fl;
	uint32_t n_step_fl;
	uint32_t ext_on;
	uint32_t ext_off;
	uint32_t hb_dc_ctl_field;
};

static const struct pwm_hb_config hb_standard[5] = {
	{
		/* Heartbeat Standard Example: Type A */
		.prsc = 0U,
		.ctr = 745U,
		.n_step_rs = 33U,
		.dcr = 745U,
		.ctr_fl = 745U,
		.max_dc_fl = 745U,
		.n_step_fl = 33U,
		.ext_on = 0U,
		.ext_off = 0U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_STANDARD,
	},
	{
		/* Heartbeat Standard Example: Type B */
		.prsc = 0U,
		.ctr = 181U,
		.n_step_rs = 45U,
		.dcr = 181U,
		.ctr_fl = 181U,
		.max_dc_fl = 181U,
		.n_step_fl = 45U,
		.ext_on = 0U,
		.ext_off = 0U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_STANDARD,
	},
	{
		/* Heartbeat Standard Example: Type C */
		.prsc = 0U,
		.ctr = 69U,
		.n_step_rs = 17U,
		.dcr = 69U,
		.ctr_fl = 69U,
		.max_dc_fl = 69U,
		.n_step_fl = 17U,
		.ext_on = 0U,
		.ext_off = 28U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_STANDARD,
	},
	{
		/* Heartbeat Standard Example: Type D */
		.prsc = 0U,
		.ctr = 222U,
		.n_step_rs = 56U,
		.dcr = 222U,
		.ctr_fl = 256U,
		.max_dc_fl = 256U,
		.n_step_fl = 64U,
		.ext_on = 20U,
		.ext_off = 80U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_STANDARD,
	},
	{
		/* Heartbeat Standard Example: Type D1 */
		.prsc = 0U,
		.ctr = 151U,
		.n_step_rs = 28U,
		.dcr = 112U,
		.ctr_fl = 151U,
		.max_dc_fl = 112U,
		.n_step_fl = 28U,
		.ext_on = 40U,
		.ext_off = 80U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_STANDARD,
	},
};

static const struct pwm_hb_config hb_visual[5] = {
	{
		/* Heartbeat Visual Example: Type A */
		.prsc = 0U,
		.ctr = 745U,
		.n_step_rs = 33U,
		.dcr = 745U,
		.ctr_fl = 745U,
		.max_dc_fl = 745U,
		.n_step_fl = 33U,
		.ext_on = 0U,
		.ext_off = 40U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_VISUAL,
	},
	{
		/* Heartbeat Visual Example: Type B */
		.prsc = 0U,
		.ctr = 438U,
		.n_step_rs = 19U,
		.dcr = 438U,
		.ctr_fl = 438U,
		.max_dc_fl = 438U,
		.n_step_fl = 19U,
		.ext_on = 0U,
		.ext_off = 0U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_VISUAL,
	},
	{
		/* Heartbeat Visual Example: Type C */
		.prsc = 0U,
		.ctr = 162U,
		.n_step_rs = 7U,
		.dcr = 162U,
		.ctr_fl = 162U,
		.max_dc_fl = 162U,
		.n_step_fl = 7U,
		.ext_on = 0U,
		.ext_off = 28U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_VISUAL,
	},
	{
		/* Heartbeat Visual Example: Type D */
		.prsc = 0U,
		.ctr = 530U,
		.n_step_rs = 23U,
		.dcr = 530U,
		.ctr_fl = 622U,
		.max_dc_fl = 622U,
		.n_step_fl = 27U,
		.ext_on = 20U,
		.ext_off = 80U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_VISUAL,
	},
	{
		/* Heartbeat Visual Example: Type D1 */
		.prsc = 0U,
		.ctr = 369U,
		.n_step_rs = 12U,
		.dcr = 277U,
		.ctr_fl = 369U,
		.max_dc_fl = 277U,
		.n_step_fl = 12U,
		.ext_on = 40U,
		.ext_off = 80U,
		.hb_dc_ctl_field = NPCM_PWM_HBM_VISUAL,
	},
};

static void pwm_npcm_configure(const struct device *dev, uint32_t cycles)
{
	const struct pwm_npcm_config *config = dev->config;
	uint8_t ctl;
	uint8_t ctlex;

	/* Disable PWM for module configuration first */
	ctl = sys_read8(config->base + NPCM_PWMCTL) & ~BIT(NPCM_PWMCTL_PWR);
	sys_write8(ctl, config->base + NPCM_PWMCTL);

	ctl &= ~BIT(NPCM_PWMCTL_INVP);
	ctl &= ~NPCM_PWMCTL_HB_DC_CTL;
	sys_write8(ctl, config->base + NPCM_PWMCTL);

	/* Select APB CLK/LFCLK clock sources to PWM module by default */
	ctlex = sys_read8(config->base + NPCM_PWMCTLEX) & ~NPCM_PWMCTLEX_FCK_SEL;
	sys_write8(ctlex, config->base + NPCM_PWMCTLEX);

	if (cycles == NPCM_PWM_LFCLK) {
		ctl |= BIT(NPCM_PWMCTL_CKSEL);
	} else {
		ctl &= ~BIT(NPCM_PWMCTL_CKSEL);
	}
	sys_write8(ctl, config->base + NPCM_PWMCTL);
}

static const struct pwm_hb_config *get_heartbeat_config(pwm_flags_t flags)
{
	const struct pwm_hb_config *hb_array;

	if ((flags & NPCM_PWM_HB_STANDARD) != 0U) {
		hb_array = hb_standard;
	} else {
		hb_array = hb_visual;
	}

	if ((flags & NPCM_PWM_HB_TYPE_A) != 0U) {
		return &hb_array[0];
	} else if ((flags & NPCM_PWM_HB_TYPE_B) != 0U) {
		return &hb_array[1];
	} else if ((flags & NPCM_PWM_HB_TYPE_C) != 0U) {
		return &hb_array[2];
	} else if ((flags & NPCM_PWM_HB_TYPE_D) != 0U) {
		return &hb_array[3];
	} else if ((flags & NPCM_PWM_HB_TYPE_D1) != 0U) {
		return &hb_array[4];
	}

	return &hb_array[0];
}

static void pwm_npcm_configure_heartbeat(const struct device *dev,
					 const struct pwm_hb_config *hb_cfg)
{
	const struct pwm_npcm_config *config = dev->config;
	uint8_t ctl;

	ctl = sys_read8(config->base + NPCM_PWMCTL) & ~BIT(NPCM_PWMCTL_PWR);
	sys_write8(ctl, config->base + NPCM_PWMCTL);
	sys_write16((uint16_t)hb_cfg->prsc, config->base + NPCM_PRSC);
	ctl |= BIT(NPCM_PWMCTL_CKSEL);
	sys_write8(ctl, config->base + NPCM_PWMCTL);
	ctl &= ~NPCM_PWMCTL_HB_DC_CTL;
	ctl |= (uint8_t)FIELD_PREP(NPCM_PWMCTL_HB_DC_CTL, hb_cfg->hb_dc_ctl_field);
	sys_write8(ctl, config->base + NPCM_PWMCTL);
	ctl |= BIT(NPCM_PWMCTL_HBNK_SEL);
	sys_write8(ctl, config->base + NPCM_PWMCTL);
	sys_write16((uint16_t)hb_cfg->ctr, config->base + NPCM_CTR);
	sys_write8((uint8_t)hb_cfg->n_step_rs, config->base + NPCM_N_STEP_RS);
	sys_write16((uint16_t)hb_cfg->dcr, config->base + NPCM_DCR);
	sys_write16((uint16_t)hb_cfg->ctr_fl, config->base + NPCM_CTR_FL);
	sys_write16((uint16_t)hb_cfg->max_dc_fl, config->base + NPCM_MAX_DC_FL);
	sys_write8((uint8_t)hb_cfg->n_step_fl, config->base + NPCM_N_STEP_FL);
	sys_write8((uint8_t)hb_cfg->ext_on, config->base + NPCM_EXT_ON);
	sys_write8((uint8_t)hb_cfg->ext_off, config->base + NPCM_EXT_OFF);
	ctl |= BIT(NPCM_PWMCTL_PWR);
	sys_write8(ctl, config->base + NPCM_PWMCTL);
}

static int pwm_npcm_set_cycles(const struct device *dev, uint32_t channel, uint32_t period_cycles,
			       uint32_t pulse_cycles, pwm_flags_t flags)
{
	/* Single channel for each PWM device */
	ARG_UNUSED(channel);

	const struct pwm_npcm_config *config = dev->config;
	struct pwm_npcm_data *const data = dev->data;
	uint32_t prescaler;
	uint32_t prsc;
	uint32_t ctr;
	uint32_t dcr;
	uint8_t ctl;
	int ret;

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("PWM configure failed (%d)", ret);
		return ret;
	}

	/* Leave heartbeat mode left over from a previous call */
	ctl = sys_read8(config->base + NPCM_PWMCTL);
	if ((flags & (NPCM_PWM_HB_STANDARD | NPCM_PWM_HB_VISUAL)) == 0U &&
	    ((ctl & BIT(NPCM_PWMCTL_HBNK_SEL)) != 0U ||
	     FIELD_GET(NPCM_PWMCTL_HB_DC_CTL, ctl) != NPCM_PWM_HBM_NORMAL)) {
		ctl &= ~BIT(NPCM_PWMCTL_PWR);
		sys_write8(ctl, config->base + NPCM_PWMCTL);
		ctl &= ~BIT(NPCM_PWMCTL_HBNK_SEL);
		sys_write8(ctl, config->base + NPCM_PWMCTL);
		ctl &= ~NPCM_PWMCTL_HB_DC_CTL;
		sys_write8(ctl, config->base + NPCM_PWMCTL);
		if (data->cycles_per_sec == NPCM_PWM_LFCLK) {
			ctl |= BIT(NPCM_PWMCTL_CKSEL);
		} else {
			ctl &= ~BIT(NPCM_PWMCTL_CKSEL);
		}
		sys_write8(ctl, config->base + NPCM_PWMCTL);
	}

	ctl = sys_read8(config->base + NPCM_PWMCTL) | BIT(NPCM_PWMCTL_PWR);

	if ((flags & PWM_POLARITY_INVERTED) != 0U) {
		ctl |= BIT(NPCM_PWMCTL_INVP);
	} else {
		ctl &= ~BIT(NPCM_PWMCTL_INVP);
	}

	if ((flags & NPCM_PWM_SYNC) != 0U) {
		ctl |= BIT(NPCM_PWMCTL_SYNC);
	} else {
		ctl &= ~BIT(NPCM_PWMCTL_SYNC);
	}

	if (pulse_cycles == 0U) {
		ctl &= ~BIT(NPCM_PWMCTL_PWR);
		sys_write8(ctl, config->base + NPCM_PWMCTL);
		return 0;
	}

	prescaler = (period_cycles - 1U) / NPCM_PWM_MAX_PERIOD_CYCLES + 1U;
	if (prescaler > NPCM_PWM_MAX_PRESCALER) {
		return -EINVAL;
	}

	/* A pulse shorter than one prescaled clock cannot be generated, disable PWM */
	if (pulse_cycles < prescaler) {
		ctl &= ~BIT(NPCM_PWMCTL_PWR);
		sys_write8(ctl, config->base + NPCM_PWMCTL);
		return 0;
	}

	prsc = prescaler - 1U;
	ctr = period_cycles / prescaler - 1U;
	dcr = pulse_cycles / prescaler - 1U;

	LOG_DBG("freq %u, pre %u, period %u, pulse %u", data->cycles_per_sec / period_cycles, prsc,
		ctr, dcr);

	/* Reconfigure only if necessary */
	if (sys_read8(config->base + NPCM_PWMCTL) != ctl ||
	    sys_read16(config->base + NPCM_PRSC) != prsc ||
	    sys_read16(config->base + NPCM_CTR) != ctr || (flags & NPCM_PWM_HB_STANDARD) != 0U ||
	    (flags & NPCM_PWM_HB_VISUAL) != 0U || (flags & NPCM_PWM_SYNC) != 0U) {
		sys_write8(sys_read8(config->base + NPCM_PWMCTL) & ~BIT(NPCM_PWMCTL_PWR),
			   config->base + NPCM_PWMCTL);

		sys_write16((uint16_t)prsc, config->base + NPCM_PRSC);
		sys_write16((uint16_t)ctr, config->base + NPCM_CTR);
		sys_write16((uint16_t)dcr, config->base + NPCM_DCR);

		sys_write8(ctl, config->base + NPCM_PWMCTL);

		if ((flags & (NPCM_PWM_HB_STANDARD | NPCM_PWM_HB_VISUAL)) != 0U) {
			pwm_npcm_configure_heartbeat(dev, get_heartbeat_config(flags));
		}

		return 0;
	}

	sys_write16((uint16_t)dcr, config->base + NPCM_DCR);

	return 0;
}

static int pwm_npcm_get_cycles_per_sec(const struct device *dev, uint32_t channel, uint64_t *cycles)
{
	/* Single channel for each pwm device */
	ARG_UNUSED(channel);
	struct pwm_npcm_data *const data = dev->data;

	*cycles = data->cycles_per_sec;
	return 0;
}

static DEVICE_API(pwm, pwm_npcm_driver_api) = {
	.set_cycles = pwm_npcm_set_cycles,
	.get_cycles_per_sec = pwm_npcm_get_cycles_per_sec,
};

static int pwm_npcm_init(const struct device *dev)
{
	const struct pwm_npcm_config *const config = dev->config;
	struct pwm_npcm_data *const data = dev->data;
	int ret;

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clk_dev);
		return -ENODEV;
	}

	ret = clock_control_on(config->clk_dev, (clock_control_subsys_t)config->clk_id);
	if (ret < 0) {
		LOG_ERR("Turn on PWM clock fail %d", ret);
		return ret;
	}

	ret = clock_control_get_rate(config->clk_dev, (clock_control_subsys_t)config->clk_id,
				     &data->cycles_per_sec);
	if (ret < 0) {
		LOG_ERR("Get PWM clock rate error %d", ret);
		return ret;
	}

	pwm_npcm_configure(dev, data->cycles_per_sec);

	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("PWM pinctrl setup failed (%d)", ret);
		return ret;
	}

	return 0;
}

#define NPCM_PWM_INIT(inst)                                                                        \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static const struct pwm_npcm_config pwm_npcm_cfg_##inst = {                                \
		.base = DT_INST_REG_ADDR(inst),                                                    \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                               \
		.clk_id = DT_INST_PHA(inst, clocks, clk_id),                                       \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
	};                                                                                         \
                                                                                                   \
	static struct pwm_npcm_data pwm_npcm_data_##inst;                                          \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, pwm_npcm_init, NULL, &pwm_npcm_data_##inst,                    \
			      &pwm_npcm_cfg_##inst, PRE_KERNEL_1, CONFIG_PWM_INIT_PRIORITY,        \
			      &pwm_npcm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(NPCM_PWM_INIT)
