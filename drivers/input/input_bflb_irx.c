/*
 * Copyright (c) 2025 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT bflb_irx

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#ifndef CONFIG_SOC_QCR373
#include <zephyr/drivers/gpio.h>
#endif
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(input_bflb_irx, CONFIG_INPUT_LOG_LEVEL);

#ifdef CONFIG_SOC_QCR373
#include <zephyr/drivers/input/qcr373_ir.h>
#include <zephyr/drivers/pinctrl.h>
#endif

#include <bflb_soc.h>
#include <hbn_reg.h>
#include <glb_reg.h>
#include <ir_reg.h>
#include <zephyr/dt-bindings/clock/bflb_clock_common.h>
#ifndef CONFIG_SOC_QCR373
#include <zephyr/drivers/clock_control/clock_control_bflb_common.h>
#endif

/* The default uses 2MHz input clock, however it can go up to 32 MHz */
#define BFLB_IRX_CLOCK MHZ(2)

#if defined(CONFIG_SOC_SERIES_BL60X)
#define IRX_MIN_PIN	11
#define IRX_MAX_PIN	13
#define IRX_OFFSET_PIN	10
#define IRX_PIN_OFFSET	GLB_LED_DRIVER_OFFSET
#define IRX_FIFO_OFFSET	IRRX_SWM_FIFO_CONFIG_0_OFFSET
#elif defined(CONFIG_SOC_SERIES_BL70X) || defined(CONFIG_SOC_SERIES_BL70XL)
#define IRX_MIN_PIN	17
#define IRX_MAX_PIN	31
#define IRX_OFFSET_PIN	16
#define IRX_PIN_OFFSET	GLB_LED_DRIVER_OFFSET
#define IRX_FIFO_OFFSET	IRRX_SWM_FIFO_CONFIG_0_OFFSET
#elif defined(CONFIG_SOC_QCR373)
#define IRX_FIFO_OFFSET	IR_FIFO_CONFIG_0_OFFSET
#define IRX_FIFO_THRES	1
#define IRX_DATA_COUNT_MASK GENMASK(15, 0)

#define IR_TX_CONFIG       0x00U
#define IR_TX_IRQ          0x04U
#define IR_TX_PULSE_WIDTH  0x10U
#define IR_TX_BIT_WIDTH    0x14U
#define IR_TX_FRAME_WIDTH  0x18U
#define IR_FIFO_WRITE      0x88U

#define IR_GLBCFG_TX_GATE  BIT(31)

#define IR_TX_ENABLE       BIT(0)
#define IR_TX_INVERT       BIT(1)
#define IR_TX_MODULATE     BIT(2)
#define IR_TX_DATA_ENABLE  BIT(4)
#define IR_TX_HEADER       BIT(8)
#define IR_TX_TAIL         BIT(10)
#define IR_TX_FIFO_WIDTH   GENMASK(15, 14)
#define IR_TX_BITS         GENMASK(31, 16)
#define IR_TX_UNIT         GENMASK(11, 0)
#define IR_TX_CARRIER_PH0  GENMASK(23, 16)
#define IR_TX_CARRIER_PH1  GENMASK(31, 24)

#define IR_IRQ_END         BIT(0)
#define IR_IRQ_CLEAR_END   BIT(16)
/* Enable end status for polling and mask all TX interrupts. */
#define IR_TX_IRQ_CONFIG   (GENMASK(10, 8) | BIT(24))
#define IR_FIFO_TX_CLEAR   BIT(2)
#define IR_FIFO_TX_FREE    GENMASK(2, 0)

#define NEC_CARRIER_HZ      38000U
#define NEC_TX_TIMEOUT_MS   100U
#elif defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL808)
#define IRX_MIN_PIN	9
#define IRX_MAX_PIN	23
#define IRX_OFFSET_PIN	8
#define IRX_PIN_OFFSET	GLB_IR_CFG1_OFFSET
#define IRX_FIFO_OFFSET	IR_FIFO_CONFIG_0_OFFSET
#define IRX_FIFO_THRES	1
#else
#error Unsupported Platform
#endif

#ifndef IRX_DATA_COUNT_MASK
#define IRX_DATA_COUNT_MASK IR_STS_IRRX_DATA_CNT_MASK
#endif

#define NEC_FRAME_BITS 32U

#define IRX_US_TO_PW(rate, us) (((rate / USEC_PER_SEC) * us  - 1) & UINT16_MAX)
#define IRX_PW_TO_US(rate, pw) ((pw * USEC_PER_SEC) / rate)

#define IRX_WAIT_TIMEOUT_MS 1000

/* 1.7 ms (halfway between NEC 0 and NEC 1) */
#define IRX_NEC_DATA_THRESHOLD_US	1700
/* 4.5 ms, matches NEC spec*/
#define IRX_NEC_END_THRESHOLD_US	4500
/* 1.3 ms ? */
#define IRX_RC5_DATA_THRESHOLD_US	1300
/* 2.5 ms */
#define IRX_RC5_END_THRESHOLD_US	2500
/* Default to 4.5 ms end pulse for pulse width mode */
#define IRX_DEFAULT_PW_END_US		4500

enum bflb_irx_protocol {
	PROTOCOL_NEC = 0,
	PROTOCOL_RC5 = 1,
	PROTOCOL_PW = 2,
};

struct bflb_irx_data {
	struct device const *dev;
	uint32_t clock_rate;
	struct k_work_delayable fetch_work;
#ifdef CONFIG_SOC_QCR373
	struct k_mutex tx_lock;
#endif
};

struct bflb_irx_config {
#ifdef CONFIG_SOC_QCR373
	const struct device *clock;
	clock_control_subsys_t clock_id;
	const struct pinctrl_dev_config *pins;
	bool tx_enabled;
	bool tx_invert;
#else
	struct gpio_dt_spec gpio;
#endif
	uintptr_t reg;
	void (*irq_config_func)(const struct device *dev);
	enum bflb_irx_protocol protocol;
	uint32_t pw_end_pulse_width;
	bool invert;
	uint16_t deglitch_cnt;
};

#ifdef CONFIG_SOC_QCR373

static int qcr373_ir_init_clock(const struct bflb_irx_config *config, uint32_t *rate)
{
	const uintptr_t clock = GLB_BASE + GLB_IR_CFG0_OFFSET;
	const uint32_t root = sys_read32(HBN_BASE + HBN_GLB_OFFSET);
	const uintptr_t source = (root & BIT(HBN_ROOT_CLK_SEL_POS)) != 0U
					 ? BFLB_CLKID_CLK_CRYSTAL : BFLB_CLKID_CLK_RC32M;
	uint32_t xclk;
	uint32_t divider;
	uint32_t divider_bits;
	int ret;

	ret = clock_control_get_rate(config->clock, (clock_control_subsys_t)source, &xclk);
	if (ret != 0) {
		return ret;
	}

	/* The QCR373 IR divider takes AP XCLK as its input. */
	divider = DIV_ROUND_CLOSEST(xclk, BFLB_IRX_CLOCK);
	if (divider == 0U || divider > BIT(GLB_IR_CLK_DIV_LEN)) {
		return -EINVAL;
	}

	divider_bits = FIELD_PREP(GLB_IR_CLK_DIV_MSK, divider - 1U);
	if ((sys_read32(clock) & GLB_IR_CLK_DIV_MSK) != divider_bits) {
		uint32_t val;

		ret = clock_control_off(config->clock, config->clock_id);
		if (ret != 0) {
			return ret;
		}
		val = sys_read32(clock);
		sys_write32((val & ~GLB_IR_CLK_DIV_MSK) | divider_bits, clock);
	}

	ret = clock_control_on(config->clock, config->clock_id);
	if (ret == 0) {
		*rate = xclk / divider;
	}

	return ret;
}

int qcr373_ir_send_nec(const struct device *dev, uint32_t frame)
{
	const struct bflb_irx_config *cfg = dev->config;
	struct bflb_irx_data *data = dev->data;
	uint32_t tx_config;
	k_timepoint_t deadline;
	int ret;

	if (!cfg->tx_enabled) {
		return -ENOTSUP;
	}
	if (k_mutex_lock(&data->tx_lock, K_NO_WAIT) != 0) {
		return -EBUSY;
	}

	sys_write32(IR_TX_IRQ_CONFIG | IR_IRQ_CLEAR_END, cfg->reg + IR_TX_IRQ);
	sys_set_bits(cfg->reg + IR_FIFO_CONFIG_0_OFFSET, IR_FIFO_TX_CLEAR);
	if ((sys_read32(cfg->reg + IR_FIFO_CONFIG_1_OFFSET) & IR_FIFO_TX_FREE) == 0U) {
		ret = -EIO;
		goto unlock;
	}

	tx_config = sys_read32(cfg->reg + IR_TX_CONFIG);
	sys_write32(tx_config | IR_TX_ENABLE, cfg->reg + IR_TX_CONFIG);
	sys_write32(frame, cfg->reg + IR_FIFO_WRITE);

	deadline = sys_timepoint_calc(K_MSEC(NEC_TX_TIMEOUT_MS));
	while ((sys_read32(cfg->reg + IR_TX_IRQ) & IR_IRQ_END) == 0U &&
	       !sys_timepoint_expired(deadline)) {
		(void)k_sleep(K_MSEC(1));
	}

	ret = (sys_read32(cfg->reg + IR_TX_IRQ) & IR_IRQ_END) != 0U ? 0 : -ETIMEDOUT;
	sys_write32(tx_config, cfg->reg + IR_TX_CONFIG);
	sys_write32(IR_TX_IRQ_CONFIG | IR_IRQ_CLEAR_END, cfg->reg + IR_TX_IRQ);
	sys_set_bits(cfg->reg + IR_FIFO_CONFIG_0_OFFSET, IR_FIFO_TX_CLEAR);

unlock:
	(void)k_mutex_unlock(&data->tx_lock);
	return ret;
}

static int qcr373_ir_configure_tx(const struct bflb_irx_config *cfg, uint32_t rate)
{
	uint32_t carrier_ticks = DIV_ROUND_CLOSEST(rate, NEC_CARRIER_HZ);
	uint32_t carrier_ph0 = DIV_ROUND_CLOSEST(carrier_ticks, 3U);
	uint32_t carrier_ph1 = carrier_ticks - carrier_ph0;
	uint32_t unit = DIV_ROUND_CLOSEST((uint64_t)rate * 5625U, 10000000U);
	uint32_t tx_config = IR_TX_MODULATE | IR_TX_DATA_ENABLE | IR_TX_HEADER |
			     IR_TX_TAIL | FIELD_PREP(IR_TX_FIFO_WIDTH, 3U) |
			     FIELD_PREP(IR_TX_BITS, NEC_FRAME_BITS - 1U);

	if (unit - 1U > FIELD_GET(IR_TX_UNIT, IR_TX_UNIT) ||
	    carrier_ph0 - 1U > FIELD_GET(IR_TX_CARRIER_PH0, IR_TX_CARRIER_PH0) ||
	    carrier_ph1 - 1U > FIELD_GET(IR_TX_CARRIER_PH1, IR_TX_CARRIER_PH1)) {
		return -EINVAL;
	}

	if (cfg->tx_invert) {
		tx_config |= IR_TX_INVERT;
	}
	sys_set_bits(GLB_BASE + GLB_IR_CFG1_OFFSET, IR_GLBCFG_TX_GATE);
	sys_write32(tx_config, cfg->reg + IR_TX_CONFIG);
	sys_write32(IR_TX_IRQ_CONFIG | IR_IRQ_CLEAR_END, cfg->reg + IR_TX_IRQ);
	sys_write32(FIELD_PREP(IR_TX_UNIT, unit - 1U) |
			    FIELD_PREP(IR_TX_CARRIER_PH0, carrier_ph0 - 1U) |
			    FIELD_PREP(IR_TX_CARRIER_PH1, carrier_ph1 - 1U),
		    cfg->reg + IR_TX_PULSE_WIDTH);
	/* Widths are encoded as the number of NEC units minus one. */
	sys_write32(2U << 24, cfg->reg + IR_TX_BIT_WIDTH);
	sys_write32((7U << 8) | 15U, cfg->reg + IR_TX_FRAME_WIDTH);

	return 0;
}

#else

static uint32_t bflb_irx_get_set_clock(void)
{
	uint32_t ir_divider, set_divider;
	uint32_t uclk;
	const struct device *clock_ctrl =  DEVICE_DT_GET_ANY(bflb_clock_controller);
	uint32_t main_clock = clock_bflb_get_root_clock();

	if (main_clock == BFLB_MAIN_CLOCK_RC32M || main_clock == BFLB_MAIN_CLOCK_PLL_RC32M) {
		uclk = BFLB_RC32M_FREQUENCY;
	} else {
		clock_control_get_rate(clock_ctrl, (void *)BFLB_CLKID_CLK_CRYSTAL, &uclk);
	}

	/* Set divider so the output clock is BFLB_IRX_CLOCK */
	set_divider = uclk / BFLB_IRX_CLOCK - 1;
#if defined(CONFIG_SOC_SERIES_BL60X) || defined(CONFIG_SOC_SERIES_BL70X) || \
	defined(CONFIG_SOC_SERIES_BL70XL)
	ir_divider = sys_read32(GLB_BASE + GLB_CLK_CFG2_OFFSET);
	ir_divider &= GLB_IR_CLK_DIV_UMSK;
	ir_divider |= (set_divider << GLB_IR_CLK_DIV_POS) & GLB_IR_CLK_DIV_MSK;
	sys_write32(ir_divider, GLB_BASE + GLB_CLK_CFG2_OFFSET);
#else
	ir_divider = sys_read32(GLB_BASE + GLB_IR_CFG0_OFFSET);
	ir_divider &= GLB_IR_CLK_DIV_UMSK;
	ir_divider |= (set_divider << GLB_IR_CLK_DIV_POS) & GLB_IR_CLK_DIV_MSK;
	sys_write32(ir_divider, GLB_BASE + GLB_IR_CFG0_OFFSET);
#endif
	ir_divider = (ir_divider & GLB_IR_CLK_DIV_MSK) >> GLB_IR_CLK_DIV_POS;

	return uclk / (ir_divider + 1);
}

#endif

static int bflb_irx_configure(struct device const *dev)
{
	struct bflb_irx_config const *cfg = dev->config;
	struct bflb_irx_data *data = dev->data;
	uint32_t tmp;
	uint16_t data_threshold, end_threshold;

	tmp = sys_read32(cfg->reg + IRRX_CONFIG_OFFSET);
	tmp &= ~IR_CR_IRRX_MODE_MASK;
	tmp |= cfg->protocol << IR_CR_IRRX_MODE_SHIFT;
	if (cfg->invert) {
		tmp |= IR_CR_IRRX_IN_INV;
	} else {
		tmp &= ~IR_CR_IRRX_IN_INV;
	}
	if (cfg->deglitch_cnt > 0) {
		tmp |= IR_CR_IRRX_DEG_EN;
		tmp &= ~IR_CR_IRRX_DEG_CNT_MASK;
		tmp |= (cfg->deglitch_cnt << IR_CR_IRRX_DEG_CNT_SHIFT) & IR_CR_IRRX_DEG_CNT_MASK;
	} else {
		tmp &= ~IR_CR_IRRX_DEG_EN;
	}
	sys_write32(tmp, cfg->reg + IRRX_CONFIG_OFFSET);

	if (cfg->protocol == PROTOCOL_NEC) {
		data_threshold = IRX_US_TO_PW(data->clock_rate, IRX_NEC_DATA_THRESHOLD_US);
		end_threshold = IRX_US_TO_PW(data->clock_rate, IRX_NEC_END_THRESHOLD_US);
	} else if (cfg->protocol == PROTOCOL_RC5) {
		data_threshold = IRX_US_TO_PW(data->clock_rate, IRX_RC5_DATA_THRESHOLD_US);
		end_threshold = IRX_US_TO_PW(data->clock_rate, IRX_RC5_END_THRESHOLD_US);
	} else {
		/* PW: doesn't care, have a value*/
		data_threshold = 0x1000;
		end_threshold = IRX_US_TO_PW(data->clock_rate, cfg->pw_end_pulse_width);
	}

	tmp = end_threshold << IR_CR_IRRX_END_TH_SHIFT | data_threshold;
	sys_write32(tmp, cfg->reg + IRRX_PW_CONFIG_OFFSET);

#if defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL808) || \
	defined(CONFIG_SOC_QCR373)
	tmp = sys_read32(cfg->reg + IR_FIFO_CONFIG_1_OFFSET);
	tmp &= ~IR_RX_FIFO_TH_MASK;
	tmp |= IRX_FIFO_THRES << IR_RX_FIFO_TH_SHIFT;
	sys_write32(tmp, cfg->reg + IR_FIFO_CONFIG_1_OFFSET);
#endif

	/* Setup Interrupts */
	tmp = sys_read32(cfg->reg + IRRX_INT_STS_OFFSET);
	tmp |= IR_CR_IRRX_END_EN;
	tmp |= IR_CR_IRRX_END_CLR;
#if defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL808) || \
	defined(CONFIG_SOC_QCR373)
	if (!IS_ENABLED(CONFIG_SOC_QCR373) || cfg->protocol == PROTOCOL_PW) {
		tmp |= IR_CR_IRRX_FRDY_EN | IR_CR_IRRX_FER_EN;
	} else {
		tmp &= ~(IR_CR_IRRX_FRDY_EN | IR_CR_IRRX_FER_EN);
		tmp |= IR_CR_IRRX_FRDY_MASK | IR_CR_IRRX_FER_MASK;
	}
	if (cfg->protocol == PROTOCOL_PW) {
		tmp &= ~IR_CR_IRRX_FRDY_MASK;
	}
#endif
	tmp &= ~IR_CR_IRRX_END_MASK;
	sys_write32(tmp, cfg->reg + IRRX_INT_STS_OFFSET);

	return 0;
}

static void bflb_irx_isr_handle_prot(const struct device *dev)
{
	const struct bflb_irx_config *cfg = dev->config;
	uint32_t data_count, data;
	int ret;

	data_count = sys_read32(cfg->reg + IRRX_DATA_COUNT_OFFSET) & IRX_DATA_COUNT_MASK;
	if (IS_ENABLED(CONFIG_SOC_QCR373) && cfg->protocol == PROTOCOL_NEC &&
	    data_count != NEC_FRAME_BITS) {
		return;
	}

	data = sys_read32(cfg->reg + IRRX_DATA_WORD0_OFFSET);
	ret = input_report(dev, INPUT_EV_MSC, INPUT_MSC_SCAN, data, true, K_FOREVER);
	if (ret < 0) {
		LOG_ERR("Message failed to be enqueued: %d", ret);
	}
	if (data_count <= 32) {
		return;
	}
	data = sys_read32(cfg->reg + IRRX_DATA_WORD1_OFFSET);
	if (data == 0) {
		return;
	}
	ret = input_report(dev, INPUT_EV_MSC, INPUT_MSC_SCAN, data, true, K_FOREVER);
	if (ret < 0) {
		LOG_ERR("Message failed to be enqueued: %d", ret);
	}
}

#if defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL808) || \
	defined(CONFIG_SOC_QCR373)

static void bflb_irx_isr_handle_pw(const struct device *dev)
{
	const struct bflb_irx_config *cfg = dev->config;
	struct bflb_irx_data *data = dev->data;
	volatile uint32_t tmp;
	volatile uint32_t x;
	int ret;
	k_timepoint_t end_timeout = sys_timepoint_calc(K_MSEC(IRX_WAIT_TIMEOUT_MS));

	while ((sys_read32(cfg->reg + IR_FIFO_CONFIG_1_OFFSET) & IR_RX_FIFO_CNT_MASK
		|| !(sys_read32(cfg->reg + IRRX_INT_STS_OFFSET) & IRRX_END_INT))
		&& !sys_timepoint_expired(end_timeout)) {
		if ((sys_read32(cfg->reg + IR_FIFO_CONFIG_1_OFFSET) & IR_RX_FIFO_CNT_MASK) == 0) {
			continue;
		}
		x = sys_read32(cfg->reg + IR_FIFO_RDATA_OFFSET);
		ret = input_report(dev, INPUT_EV_MSC, INPUT_MSC_SCAN,
				   IRX_PW_TO_US(data->clock_rate, x), true, K_FOREVER);
		if (ret < 0) {
			LOG_ERR("Message failed to be enqueued: %d", ret);
			break;
		}
	}

	if (sys_timepoint_expired(end_timeout)) {
		LOG_ERR("Timed out");
	}

	tmp = sys_read32(cfg->reg + IRRX_CONFIG_OFFSET);
	tmp &= ~IR_CR_IRRX_EN;
	sys_write32(tmp, cfg->reg + IRRX_CONFIG_OFFSET);

	tmp = sys_read32(cfg->reg + IRX_FIFO_OFFSET);
	if (tmp & IR_RX_FIFO_OVERFLOW) {
		LOG_ERR("Too many pulses, FIFO overflow!");
	}
	tmp |= IR_RX_FIFO_CLR;
	sys_write32(tmp, cfg->reg + IRX_FIFO_OFFSET);

	tmp = sys_read32(cfg->reg + IRRX_INT_STS_OFFSET);
	tmp |= IR_CR_IRRX_END_CLR;
	tmp &= ~(IR_CR_IRRX_FRDY_MASK | IR_CR_IRRX_END_MASK);
	sys_write32(tmp, cfg->reg + IRRX_INT_STS_OFFSET);
}

#else

static void bflb_irx_isr_handle_pw(const struct device *dev)
{
	const struct bflb_irx_config *cfg = dev->config;
	struct bflb_irx_data *data = dev->data;
	volatile uint32_t tmp;
	volatile uint32_t x;
	int ret;

	while (sys_read32(cfg->reg + IRRX_SWM_FIFO_CONFIG_0_OFFSET) & IR_RX_FIFO_CNT_MASK) {
		x = sys_read32(cfg->reg + IRRX_SWM_FIFO_RDATA_OFFSET);
		ret = input_report(dev, INPUT_EV_MSC, INPUT_MSC_SCAN,
				   IRX_PW_TO_US(data->clock_rate, x), true, K_FOREVER);
		if (ret < 0) {
			LOG_ERR("Message failed to be enqueued: %d", ret);
			break;
		}
	}

	tmp = sys_read32(cfg->reg + IRX_FIFO_OFFSET);
	if (tmp & IR_RX_FIFO_OVERFLOW) {
		LOG_ERR("Too many pulses, FIFO overflow!");
	}
	tmp |= IR_RX_FIFO_CLR;
	sys_write32(tmp, cfg->reg + IRX_FIFO_OFFSET);
}

#endif

static void bflb_irx_fetch_work_handler(struct k_work *item)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(item);
	struct bflb_irx_data *data = CONTAINER_OF(dwork, struct bflb_irx_data, fetch_work);
	struct bflb_irx_config const *cfg = data->dev->config;
	uint32_t tmp;

	if (cfg->protocol == PROTOCOL_PW) {
		bflb_irx_isr_handle_pw(data->dev);
	} else {
		bflb_irx_isr_handle_prot(data->dev);
		if (IS_ENABLED(CONFIG_SOC_QCR373)) {
			tmp = sys_read32(cfg->reg + IRRX_INT_STS_OFFSET);
			tmp |= IR_CR_IRRX_END_CLR;
			tmp &= ~IR_CR_IRRX_END_MASK;
			sys_write32(tmp, cfg->reg + IRRX_INT_STS_OFFSET);
		}
	}

	tmp = sys_read32(cfg->reg + IRRX_CONFIG_OFFSET);
	tmp |= IR_CR_IRRX_EN;
	sys_write32(tmp, cfg->reg + IRRX_CONFIG_OFFSET);
}

static int bflb_irx_init(struct device const *dev)
{
	struct bflb_irx_config const *config = dev->config;
	struct bflb_irx_data *data = dev->data;
	uint32_t tmp;
	int ret;
#ifndef CONFIG_SOC_QCR373
	struct gpio_dt_spec const *gpio = &config->gpio;
#endif

	data->dev = dev;

#ifdef CONFIG_SOC_QCR373
	if (!device_is_ready(config->clock)) {
		return -ENODEV;
	}

	ret = pinctrl_apply_state(config->pins, PINCTRL_STATE_DEFAULT);
	if (ret != 0) {
		return ret;
	}
	ret = qcr373_ir_init_clock(config, &data->clock_rate);
	if (ret != 0) {
		return ret;
	}
	if (config->tx_enabled) {
		k_mutex_init(&data->tx_lock);
		ret = qcr373_ir_configure_tx(config, data->clock_rate);
	}
	if (ret != 0) {
		if (clock_control_off(config->clock, config->clock_id) != 0) {
			LOG_ERR("Could not disable IR clock");
		}
		return ret;
	}
#else
	if (!gpio_is_ready_dt(gpio)) {
		LOG_ERR_DEVICE_NOT_READY(gpio->port);
		return -ENODEV;
	}

	/* IRX is a special case where the GPIO mode is SWGPIO input */
	(void)gpio_pin_configure_dt(gpio, GPIO_INPUT);

	/* Select GPIO */
	tmp = sys_read32(GLB_BASE + IRX_PIN_OFFSET);
	tmp &= GLB_IR_RX_GPIO_SEL_UMSK;
	tmp |= ((gpio->pin - IRX_OFFSET_PIN) << GLB_IR_RX_GPIO_SEL_POS) & GLB_IR_RX_GPIO_SEL_MSK;
	sys_write32(tmp, GLB_BASE + IRX_PIN_OFFSET);

	data->clock_rate = bflb_irx_get_set_clock();
#endif
#ifdef CONFIG_SOC_QCR373
	k_work_init_delayable(&data->fetch_work, bflb_irx_fetch_work_handler);
#endif
	ret = bflb_irx_configure(dev);
	if (ret < 0) {
		return ret;
	}
	if (!IS_ENABLED(CONFIG_SOC_QCR373)) {
		config->irq_config_func(dev);
		k_work_init_delayable(&data->fetch_work, bflb_irx_fetch_work_handler);
	}

	tmp = sys_read32(config->reg + IRX_FIFO_OFFSET);
	tmp |= IR_RX_FIFO_CLR;
	sys_write32(tmp, config->reg + IRX_FIFO_OFFSET);

	if (!IS_ENABLED(CONFIG_SOC_QCR373)) {
		sys_write32(0, config->reg + IRRX_DATA_WORD0_OFFSET);
		sys_write32(0, config->reg + IRRX_DATA_WORD1_OFFSET);
	} else {
		config->irq_config_func(dev);
	}

	tmp = sys_read32(config->reg + IRRX_CONFIG_OFFSET);
	tmp |= IR_CR_IRRX_EN;
	sys_write32(tmp, config->reg + IRRX_CONFIG_OFFSET);

	return 0;
}

#if defined(CONFIG_SOC_SERIES_BL61X) || defined(CONFIG_SOC_SERIES_BL808) || \
	defined(CONFIG_SOC_QCR373)
static void bflb_irx_isr(const struct device *dev)
{
	const struct bflb_irx_config *cfg = dev->config;
	struct bflb_irx_data *data = dev->data;
	volatile uint32_t tmp;
	bool has_data = sys_read32(cfg->reg + IR_FIFO_CONFIG_1_OFFSET) & IR_RX_FIFO_CNT_MASK
		|| sys_read32(cfg->reg + IRRX_INT_STS_OFFSET) & IRRX_FRDY_INT;

	if (IS_ENABLED(CONFIG_SOC_QCR373) && cfg->protocol != PROTOCOL_PW &&
	    (sys_read32(cfg->reg + IRRX_INT_STS_OFFSET) & IRRX_END_INT) == 0U) {
		return;
	}

	if (cfg->protocol != PROTOCOL_PW || !has_data) {
		tmp = sys_read32(cfg->reg + IRRX_CONFIG_OFFSET);
		tmp &= ~IR_CR_IRRX_EN;
		sys_write32(tmp, cfg->reg + IRRX_CONFIG_OFFSET);

		tmp = sys_read32(cfg->reg + IRRX_INT_STS_OFFSET);
		if (IS_ENABLED(CONFIG_SOC_QCR373) && cfg->protocol != PROTOCOL_PW) {
			/* Keep the frame latched until the work handler reads it. */
			tmp |= IR_CR_IRRX_END_MASK;
		} else {
			tmp |= IR_CR_IRRX_END_CLR;
		}
		sys_write32(tmp, cfg->reg + IRRX_INT_STS_OFFSET);
	}

	if (cfg->protocol == PROTOCOL_PW) {
		has_data = sys_read32(cfg->reg + IR_FIFO_CONFIG_1_OFFSET) & IR_RX_FIFO_CNT_MASK
			|| sys_read32(cfg->reg + IRRX_INT_STS_OFFSET) & IRRX_FRDY_INT;
		if (has_data) {
			tmp = sys_read32(cfg->reg + IRRX_INT_STS_OFFSET);
			tmp |= IR_CR_IRRX_FRDY_MASK | IR_CR_IRRX_END_MASK;
			sys_write32(tmp, cfg->reg + IRRX_INT_STS_OFFSET);
			k_work_schedule(&data->fetch_work, K_NO_WAIT);
		} else {
			tmp = sys_read32(cfg->reg + IRRX_CONFIG_OFFSET);
			tmp |= IR_CR_IRRX_EN;
			sys_write32(tmp, cfg->reg + IRRX_CONFIG_OFFSET);
		}
	} else {
		k_work_schedule(&data->fetch_work, K_NO_WAIT);
	}
}
#else

static void bflb_irx_isr(const struct device *dev)
{
	const struct bflb_irx_config *cfg = dev->config;
	struct bflb_irx_data *data = dev->data;
	volatile uint32_t tmp;

	tmp = sys_read32(cfg->reg + IRRX_CONFIG_OFFSET);
	tmp &= ~IR_CR_IRRX_EN;
	sys_write32(tmp, cfg->reg + IRRX_CONFIG_OFFSET);

	tmp = sys_read32(cfg->reg + IRRX_INT_STS_OFFSET);
	tmp |= IR_CR_IRRX_END_CLR;
	sys_write32(tmp, cfg->reg + IRRX_INT_STS_OFFSET);

	/* Don't do processing in ISR */
	k_work_schedule(&data->fetch_work, K_NO_WAIT);
}

#endif

#define IRX_BFLB_IRQ_HANDLER_DECL(n)					\
	static void bflb_irx_config_func_##n(const struct device *dev);
#define IRX_BFLB_IRQ_HANDLER_FUNC(n)					\
	.irq_config_func = bflb_irx_config_func_##n
#define IRX_BFLB_IRQ_HANDLER(n)						\
	static void bflb_irx_config_func_##n(const struct device *dev)	\
	{								\
		IRQ_CONNECT(DT_INST_IRQN(n),				\
			    DT_INST_IRQ(n, priority),			\
			    bflb_irx_isr,				\
			    DEVICE_DT_INST_GET(n),			\
			    0);						\
		irq_enable(DT_INST_IRQN(n));				\
	}

#ifdef CONFIG_SOC_QCR373
#define IRX_PIN_ASSERT(inst)
#define IRX_PINCTRL_DEFINE(inst) PINCTRL_DT_INST_DEFINE(inst);
#define IRX_SOC_CONFIG(inst)                                                                 \
	.clock = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                                    \
	.clock_id = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, id),                     \
	.pins = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),                                         \
	.tx_enabled = DT_INST_PROP(inst, tx_enabled),                                         \
	.tx_invert = DT_INST_PROP(inst, tx_invert),
#else
#define IRX_PIN_ASSERT(inst)									\
	BUILD_ASSERT(DT_INST_GPIO_PIN(inst, ir_gpios) <= IRX_MAX_PIN,				\
		     "Pin is invalid for IRX, must be at most " STRINGIFY(IRX_MAX_PIN));	\
	BUILD_ASSERT(DT_INST_GPIO_PIN(inst, ir_gpios) >= IRX_MIN_PIN,				\
		     "Pin is invalid for IRX, must be at least " STRINGIFY(IRX_MIN_PIN));
#define IRX_PINCTRL_DEFINE(inst)
#define IRX_SOC_CONFIG(inst) .gpio = GPIO_DT_SPEC_INST_GET(inst, ir_gpios),
#endif

#define BFLB_IRX_DEFINE(inst)									\
	IRX_PINCTRL_DEFINE(inst)							\
	IRX_BFLB_IRQ_HANDLER_DECL(inst)								\
	static struct bflb_irx_data bflb_irx_data_##inst;					\
	static struct bflb_irx_config const bflb_irx_config_##inst = {				\
		IRX_SOC_CONFIG(inst)					\
		.reg = DT_INST_REG_ADDR(inst),							\
		.protocol = DT_INST_ENUM_IDX(inst, protocol),					\
		.pw_end_pulse_width =								\
			DT_INST_PROP_OR(inst, pw_end_pulse_width, IRX_DEFAULT_PW_END_US),	\
		.invert = DT_INST_PROP(inst, invert),						\
		.deglitch_cnt = DT_INST_PROP(inst, deglitch_cnt),				\
		IRX_BFLB_IRQ_HANDLER_FUNC(inst)							\
	};											\
	DEVICE_DT_INST_DEFINE(inst, bflb_irx_init, NULL, &bflb_irx_data_##inst,			\
			      &bflb_irx_config_##inst, POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY,	\
			      NULL);								\
	IRX_BFLB_IRQ_HANDLER(inst)								\
	IRX_PIN_ASSERT(inst)

DT_INST_FOREACH_STATUS_OKAY(BFLB_IRX_DEFINE)
