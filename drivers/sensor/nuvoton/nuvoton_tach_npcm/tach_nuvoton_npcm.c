/*
 * Copyright (c) 2024 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nuvoton_npcm_tach

/**
 * @file
 * @brief Nuvoton NPCM tachometer sensor module driver
 *
 * This file contains a driver for the tachometer sensor module. It used to
 * capture a counter value when the signal via external pin match the condition.
 * The following is block diagram of this module when it set to mode 5.
 *
 *                            |        +-----+-----+
 *           +-----------+    |        |  Capture  |
 * APB_CLK-->| Prescaler |--->|        +-----------+
 *           +-----------+    |              |         +-----------+  TAn Pin
 *                            |        +-----+-----+   |   _   _   |   |
 *                            |---+--->|  Counter  |<--| _| |_| |_ |<--+
 *                            |   |    +-----------+   +-----------+
 * LFCLK--------------------->| CLK_SEL                Edge Detection
 *                            |
 *                            |
 *
 *          (NPCM Tachometer Mode 5, Input Capture)
 *
 * This mode is used to measure the frequency via TAn pin that are slower than
 * TACH_CLK. A transition event (rising or falling edge) received on TAn pin
 * causes a transfer of Counter contents to Capture register and reload counter.
 * Based on this value, we can compute the current RPM of external signal from
 * encoders.
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/dt-bindings/sensor/npcm_tach.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(tach_npcm, CONFIG_SENSOR_LOG_LEVEL);

/* MFT16 registers, offsets from the module base */
#define NPCM_TCNT1  0x00U /* Timer/Counter 1 */
#define NPCM_TCRA   0x02U /* Reload/Capture A */
#define NPCM_TPRSC  0x08U /* Clock prescaler, divides the APB clock by TPRSC + 1 */
#define NPCM_TCKC   0x0AU /* Clock unit control */
#define NPCM_TMCTRL 0x0CU /* Timer mode control */
#define NPCM_TECTRL 0x0EU /* Timer event control */
#define NPCM_TECLR  0x10U /* Timer event clear */
#define NPCM_TCFG   0x1CU /* Timer configuration */

/* TCKC fields */
#define NPCM_TCKC_C1CSEL  GENMASK(2, 0) /* Counter 1 clock select */
#define NPCM_TCKC_LOW_PWR 7             /* Operate in the sleep states too */

/* TMCTRL fields */
#define NPCM_TMCTRL_MDSEL GENMASK(2, 0) /* Mode select */
#define NPCM_TMCTRL_TAEN  5             /* TA pin captures and presets counter 1 */

/* TECTRL fields */
#define NPCM_TECTRL_TAPND 0 /* Input capture on the TA pin */
#define NPCM_TECTRL_TCPND 2 /* Counter 1 underflow */

/* TECLR fields */
#define NPCM_TECLR_TACLR 0
#define NPCM_TECLR_TCCLR 2

/* TCFG fields */
#define NPCM_TCFG_MFT_IN_SEL GENMASK(5, 2) /* TA input pin select */
#define NPCM_TCFG_TADBEN     6             /* TA input debounce */

/* Maximum divider of the prescaler */
#define NPCM_TACHO_PRSC_MAX         256U
/* Maximum count of counter */
#define NPCM_TACHO_CNT_MAX          0xffffU
/*
 * With LFCLK the count captured in TCRA is 2 clocks less than the period of the
 * input signal, whatever the period is. Uncorrected, the speed reads 0.6% high at
 * 3000 RPM and 4.3% high at 20000 RPM with 2 pulses per round. The value was
 * measured on npcm400_evb, the datasheet does not describe it. The prescaled APB1
 * clock does not show this offset.
 */
#define NPCM_TACHO_LFCLK_CNT_OFFSET 2U
/* Operation mode used for tachometer, the MDSEL value of mode 5 */
#define NPCM_TACH_MDSEL             4U
/* Clock selection for tachometer */
#define NPCM_CLKSEL_APBCLK          1U
#define NPCM_CLKSEL_LFCLK           4U

/* The node has no pin-select property */
#define NPCM_TACH_PIN_SELECT_NONE 0xffU

/* Device config */
struct tach_npcm_config {
	/* tachometer controller base address */
	mm_reg_t base;
	/* clock controller and the clock of this module */
	const struct device *clk_dev;
	uint32_t clk_id;
	/* sampling clock frequency of tachometer */
	uint32_t sample_clk;
	/* number of pulses (holes) per round of tachometer's input (encoder) */
	uint32_t pulses_per_round;
	/* selected pin of tachometer */
	uint8_t pin_select;
	/* pinmux configuration */
	const struct pinctrl_dev_config *pcfg;
};

/* Driver data */
struct tach_npcm_data {
	/* Input clock for tachometers */
	uint32_t input_clk;
	/* Frequency the counter really runs at */
	uint32_t count_clk;
	/* Captured counts of tachometer */
	uint32_t capture;
};

/* TACH inline local functions */
static inline void tach_npcm_start(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;
	struct tach_npcm_data *const data = dev->data;
	uint8_t reg;

	/* Set the default value of counter and capture register of timer */
	sys_write16(NPCM_TACHO_CNT_MAX, config->base + NPCM_TCNT1);
	sys_write16(NPCM_TACHO_CNT_MAX, config->base + NPCM_TCRA);

	/*
	 * Set mode 5 to tachometer module. The edge detection polarity stays
	 * falling (high-to-low transition). Enable the functionality to capture
	 * TCNT1 into TCRA and preset TCNT1 when event is triggered.
	 */
	reg = sys_read8(config->base + NPCM_TMCTRL);
	reg &= ~NPCM_TMCTRL_MDSEL;
	reg |= FIELD_PREP(NPCM_TMCTRL_MDSEL, NPCM_TACH_MDSEL) | BIT(NPCM_TMCTRL_TAEN);
	sys_write8(reg, config->base + NPCM_TMCTRL);

	/* Enable input debounce logic into TA pin. */
	sys_write8(sys_read8(config->base + NPCM_TCFG) | BIT(NPCM_TCFG_TADBEN),
		   config->base + NPCM_TCFG);

	/* Select clock source of timer 1 from no clock and start to count. */
	reg = sys_read8(config->base + NPCM_TCKC);
	reg &= ~NPCM_TCKC_C1CSEL;
	reg |= FIELD_PREP(NPCM_TCKC_C1CSEL, (data->input_clk == NPCM_TACH_FREQ_LFCLK)
						    ? NPCM_CLKSEL_LFCLK
						    : NPCM_CLKSEL_APBCLK);
	sys_write8(reg, config->base + NPCM_TCKC);
}

static inline bool tach_npcm_is_underflow(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;

	/*
	 * In mode 5, the flag TCPND indicates the TCNT1 is under
	 * underflow situation. (No edges are detected.)
	 */
	return (sys_read8(config->base + NPCM_TECTRL) & BIT(NPCM_TECTRL_TCPND)) != 0U;
}

static inline void tach_npcm_clear_underflow_flag(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;

	sys_write8(BIT(NPCM_TECLR_TCCLR), config->base + NPCM_TECLR);
}

static inline bool tach_npcm_is_captured(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;

	/*
	 * In mode 5, the flag TAPND indicates a input captured on TAn transition.
	 */
	return (sys_read8(config->base + NPCM_TECTRL) & BIT(NPCM_TECTRL_TAPND)) != 0U;
}

static inline void tach_npcm_clear_captured_flag(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;

	sys_write8(BIT(NPCM_TECLR_TACLR), config->base + NPCM_TECLR);
}

static inline uint16_t tach_npcm_get_captured_count(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;

	return sys_read16(config->base + NPCM_TCRA);
}

/* TACH local functions */
static int tach_npcm_configure(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;
	struct tach_npcm_data *const data = dev->data;
	uint8_t reg;

	/* Mode 5 is selected in tach_npcm_start() after the counter is preset */

	/* Configure clock module and its frequency of tachometer */
	if ((config->sample_clk == 0U) || (config->pulses_per_round == 0U)) {
		return -EINVAL;
	}

	if (data->input_clk == NPCM_TACH_FREQ_LFCLK) {
		if (config->sample_clk != data->input_clk) {
			LOG_ERR("%s operate freq is %u not fixed to 32kHz", dev->name,
				config->sample_clk);
			return -EINVAL;
		}

		/* Enable low power mode */
		sys_write8(sys_read8(config->base + NPCM_TCKC) | BIT(NPCM_TCKC_LOW_PWR),
			   config->base + NPCM_TCKC);
		data->count_clk = data->input_clk;
	} else {
		uint32_t prescaler;

		if (config->sample_clk > data->input_clk) {
			LOG_ERR("%s operate freq exceeds APB1 clock", dev->name);
			return -EINVAL;
		}

		/* Configure sampling freq by setting prescaler of APB1 */
		prescaler = CLAMP(data->input_clk / config->sample_clk, 1U, NPCM_TACHO_PRSC_MAX);
		sys_write8((uint8_t)(prescaler - 1U), config->base + NPCM_TPRSC);
		data->count_clk = data->input_clk / prescaler;
	}

	/* select pin to sample, a module with a fixed TA pin has nothing to select */
	if (config->pin_select != NPCM_TACH_PIN_SELECT_NONE) {
		reg = sys_read8(config->base + NPCM_TCFG);
		reg &= ~NPCM_TCFG_MFT_IN_SEL;
		reg |= FIELD_PREP(NPCM_TCFG_MFT_IN_SEL, config->pin_select);
		sys_write8(reg, config->base + NPCM_TCFG);
	}

	return 0;
}

/* TACH api functions */
static int tach_npcm_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	ARG_UNUSED(chan);
	struct tach_npcm_data *const data = dev->data;

	/* Check whether underflow flag of tachometer is occurred */
	if (tach_npcm_is_underflow(dev)) {
		/* Clear pending flags */
		tach_npcm_clear_underflow_flag(dev);
		/* Clear stale captured data */
		tach_npcm_clear_captured_flag(dev);
		data->capture = 0;

		return 0;
	}

	/* Check whether capture flag of tachometer is set */
	if (tach_npcm_is_captured(dev)) {
		/* Clear pending flags */
		tach_npcm_clear_captured_flag(dev);
		/* Save captured count */
		data->capture = NPCM_TACHO_CNT_MAX - tach_npcm_get_captured_count(dev);
		/* Add back the clocks that are missing from every period with LFCLK */
		if (data->input_clk == NPCM_TACH_FREQ_LFCLK) {
			data->capture += NPCM_TACHO_LFCLK_CNT_OFFSET;
		}
	}

	return 0;
}

static int tach_npcm_channel_get(const struct device *dev, enum sensor_channel chan,
				 struct sensor_value *val)
{
	const struct tach_npcm_config *const config = dev->config;
	struct tach_npcm_data *const data = dev->data;

	if (chan != SENSOR_CHAN_RPM) {
		return -ENOTSUP;
	}

	if (data->capture > 0) {
		/*
		 * RPM = (f * 60) / (n * TACH)
		 *   n = Pulses per round
		 *   f = Tachometer operation frequency (Hz)
		 *   TACH = Captured counts of tachometer
		 */
		val->val1 = (int32_t)(((uint64_t)data->count_clk * 60U) /
				      ((uint64_t)config->pulses_per_round * data->capture));
	} else {
		val->val1 = 0;
	}

	val->val2 = 0;

	return 0;
}

/* TACH driver registration */
static int tach_npcm_init(const struct device *dev)
{
	const struct tach_npcm_config *const config = dev->config;
	struct tach_npcm_data *const data = dev->data;
	int ret;

	if (!device_is_ready(config->clk_dev)) {
		LOG_ERR_DEVICE_NOT_READY(config->clk_dev);
		return -ENODEV;
	}

	/* Turn on device clock first and get source clock freq. */
	ret = clock_control_on(config->clk_dev, (clock_control_subsys_t)config->clk_id);
	if (ret < 0) {
		LOG_ERR("Turn on tachometer clock fail %d", ret);
		return ret;
	}

	ret = clock_control_get_rate(config->clk_dev, (clock_control_subsys_t)config->clk_id,
				     &data->input_clk);
	if (ret < 0) {
		LOG_ERR("Get tachometer clock rate error %d", ret);
		return ret;
	}

	/* Configure pin-mux for tachometer device */
	ret = pinctrl_apply_state(config->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("Tacho pinctrl setup failed (%d)", ret);
		return ret;
	}

	/* Configure tachometer and its operate freq. */
	ret = tach_npcm_configure(dev);
	if (ret < 0) {
		LOG_ERR("Config tachometer failed");
		return ret;
	}

	/* Start tachometer sensor */
	tach_npcm_start(dev);

	return 0;
}

static DEVICE_API(sensor, tach_npcm_driver_api) = {
	.sample_fetch = tach_npcm_sample_fetch,
	.channel_get = tach_npcm_channel_get,
};

#define NPCM_TACH_INIT(inst)                                                                       \
	PINCTRL_DT_INST_DEFINE(inst);                                                              \
                                                                                                   \
	static const struct tach_npcm_config tach_cfg_##inst = {                                   \
		.base = DT_INST_REG_ADDR(inst),                                                    \
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                               \
		.clk_id = DT_INST_PHA(inst, clocks, clk_id),                                       \
		.sample_clk = DT_INST_PROP(inst, sample_clk),                                      \
		.pulses_per_round = DT_INST_PROP(inst, pulses_per_round),                          \
		.pin_select = DT_INST_PROP_OR(inst, pin_select, NPCM_TACH_PIN_SELECT_NONE),        \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                      \
	};                                                                                         \
                                                                                                   \
	static struct tach_npcm_data tach_data_##inst;                                             \
                                                                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, tach_npcm_init, NULL, &tach_data_##inst,                \
				     &tach_cfg_##inst, POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY,   \
				     &tach_npcm_driver_api);

DT_INST_FOREACH_STATUS_OKAY(NPCM_TACH_INIT)
