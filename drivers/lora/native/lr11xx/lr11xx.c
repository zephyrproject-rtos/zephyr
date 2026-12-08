/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/byteorder.h>

#include "lr11xx.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lr11xx, CONFIG_LORA_LOG_LEVEL);

static int bandwidth_to_reg(enum lora_signal_bandwidth bw, uint8_t *reg)
{
	switch (bw) {
	case BW_10_KHZ:
		*reg = LR11XX_LORA_BW_10_4;
		return 0;
	case BW_15_KHZ:
		*reg = LR11XX_LORA_BW_15_6;
		return 0;
	case BW_20_KHZ:
		*reg = LR11XX_LORA_BW_20_8;
		return 0;
	case BW_31_KHZ:
		*reg = LR11XX_LORA_BW_31_25;
		return 0;
	case BW_41_KHZ:
		*reg = LR11XX_LORA_BW_41_7;
		return 0;
	case BW_62_KHZ:
		*reg = LR11XX_LORA_BW_62_5;
		return 0;
	case BW_125_KHZ:
		*reg = LR11XX_LORA_BW_125;
		return 0;
	case BW_250_KHZ:
		*reg = LR11XX_LORA_BW_250;
		return 0;
	case BW_500_KHZ:
		*reg = LR11XX_LORA_BW_500;
		return 0;
	case BW_200_KHZ:
		*reg = LR11XX_LORA_BW_200;
		return 0;
	case BW_400_KHZ:
		*reg = LR11XX_LORA_BW_400;
		return 0;
	case BW_800_KHZ:
		*reg = LR11XX_LORA_BW_800;
		return 0;
	default:
		return -EINVAL;
	}
}

static int bandwidth_to_hz(enum lora_signal_bandwidth bw, uint32_t *bw_hz)
{
	switch (bw) {
	case BW_10_KHZ:
		*bw_hz = 10417;
		return 0;
	case BW_15_KHZ:
		*bw_hz = 15625;
		return 0;
	case BW_20_KHZ:
		*bw_hz = 20833;
		return 0;
	case BW_31_KHZ:
		*bw_hz = 31250;
		return 0;
	case BW_41_KHZ:
		*bw_hz = 41667;
		return 0;
	case BW_62_KHZ:
		*bw_hz = 62500;
		return 0;
	case BW_125_KHZ:
		*bw_hz = 125000;
		return 0;
	case BW_250_KHZ:
		*bw_hz = 250000;
		return 0;
	case BW_500_KHZ:
		*bw_hz = 500000;
		return 0;
	case BW_200_KHZ:
		*bw_hz = 203125;
		return 0;
	case BW_400_KHZ:
		*bw_hz = 406250;
		return 0;
	case BW_800_KHZ:
		*bw_hz = 812500;
		return 0;
	default:
		return -EINVAL;
	}
}

static bool should_enable_ldro(enum lora_datarate sf, enum lora_signal_bandwidth bw)
{
	uint32_t bw_hz;
	int ret;

	ret = bandwidth_to_hz(bw, &bw_hz);
	__ASSERT_NO_MSG(ret == 0);
	/* Symbol time = 2^SF / BW (in seconds) */
	/* 16.38 ms = 16380 us */
	/* 2^SF / BW > 0.01638 => 2^SF * 1000000 / BW > 16380 */
	uint32_t symbol_time_us = ((1UL << sf) * 1000000UL) / bw_hz;

	return symbol_time_us > 16380;
}

static int lr11xx_validate_config(const struct device *dev, const struct lora_modem_config *config)
{
	uint8_t bw_reg;

	ARG_UNUSED(dev);

	/* Can use those bandwidths with 2.4GHz, but not with Sub-GHz */
	if (config->bandwidth == BW_200_KHZ || config->bandwidth == BW_400_KHZ
	    || config->bandwidth == BW_800_KHZ) {
		if (config->frequency < LR11XX_SUBGHZ_THRESHOLD) {
			return -EINVAL;
		}
	}

	if (bandwidth_to_reg(config->bandwidth, &bw_reg) < 0) {
		LOG_ERR("Unsupported bandwidth: %d kHz", config->bandwidth);
		return -EINVAL;
	}

	return 0;
}

static int lr11xx_set_standby(const struct device *dev, uint8_t mode)
{
	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_STANDBY, &mode, 1);
}

static int lr11xx_set_regulator_mode(const struct device *dev, uint8_t mode)
{
	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_REGULATOR_MODE, &mode, 1);
}

static int lr11xx_set_packet_type(const struct device *dev, uint8_t type)
{
	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_PACKET_TYPE, &type, 1);
}

/* IRQ1: DIO9, IRQ2: DIO11 */
static int lr11xx_set_dio_irq_params(const struct device *dev,
				     uint32_t irq1_mask, uint32_t irq2_mask)
{
	uint8_t buf[LR11XX_IRQ_SIZE*2];

	sys_put_be32(irq1_mask, &buf[0]);
	sys_put_be32(irq2_mask, &buf[LR11XX_IRQ_SIZE]);

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_DIO_IRQ_PARAMS, buf, LR11XX_IRQ_SIZE*2);
}

static int lr11xx_clear_errors(const struct device *dev)
{
	return lora_lr_write_cmd(dev, LR11XX_CMD_CLEAR_ERRORS, NULL, 0);
}

static int lr11xx_get_errors(const struct device *dev, uint16_t *errors)
{
	uint8_t buf[2];
	int ret;

	ret = lora_lr_read_cmd(dev, LR11XX_CMD_GET_ERRORS, buf, 2);
	if (ret != 0) {
		return ret;
	}

	*errors = (uint16_t)buf[0] << 8 | (uint16_t)buf[1];

	return ret;
}

static int lr11xx_configure_tcxo(const struct device *dev, uint8_t voltage, uint32_t timeout_ms)
{
	uint32_t timeout = LR11XX_MS_TO_TIMEOUT(timeout_ms);
	uint8_t buf[4];

	buf[0] = voltage;
	sys_put_be24(timeout, &buf[1]);

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_TCXO_MODE, buf, 4);
}

static int lr11xx_calibrate(const struct device *dev, uint8_t mask)
{
	return lora_lr_write_cmd(dev, LR11XX_CMD_CALIBRATE, &mask, 1);
}

static int lr11xx_calibrate_image(const struct device *dev, uint32_t freq)
{
	uint8_t buf[2];
	uint32_t freq_mhz = freq / MHZ(1);

	/* Pick a range + and - roughly 10 MHz since we recalibrate at each frequency changes */
	buf[0] = (freq_mhz - 10) / 4;
	buf[1] = DIV_ROUND_UP((freq_mhz + 10), 4);

	return lora_lr_write_cmd(dev, LR11XX_CMD_CALIBRATE_IMAGE, buf, 2);
}

static int lr11xx_set_rf_frequency(const struct device *dev, uint32_t freq)
{
	uint8_t buf[4];

	sys_put_be32(freq, buf);

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_RF_FREQUENCY, buf, 4);
}

static int lr11xx_set_modulation_params(const struct device *dev,
					uint8_t sf, uint8_t bw, uint8_t cr,
					bool ldro)
{
	uint8_t buf[4] = { sf, bw, cr, ldro };

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_MODULATION_PARAMS, buf, 4);
}

static int lr11xx_set_packet_params(const struct device *dev,
				    uint16_t preamble_len, uint8_t header_type,
				    uint8_t payload_len, uint8_t crc_mode,
				    uint8_t invert_iq)
{
	uint8_t buf[6];

	sys_put_be16(preamble_len, &buf[0]);
	buf[2] = header_type;
	buf[3] = payload_len;
	buf[4] = crc_mode;
	buf[5] = invert_iq;

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_PACKET_PARAMS, buf, 6);
}

static int lr11xx_set_sync_word(const struct device *dev, const struct lora_modem_config *config)
{
	uint8_t sync_word;

	if (config->sync_word != 0) {
		sync_word = config->sync_word;
	} else {
		sync_word = config->public_network ? LR11XX_LORA_SYNC_WORD_PUBLIC
						   : LR11XX_LORA_SYNC_WORD_PRIVATE;
	}

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_LORA_SYNCWORD, &sync_word, 1);
}

static int lr11xx_set_tx(const struct device *dev, uint32_t timeout_ms)
{
	uint32_t timeout = LR11XX_MS_TO_TIMEOUT(timeout_ms);
	uint8_t buf[3];

	if (timeout == LR11XX_TX_TIMEOUT_MAX) {
		timeout = LR11XX_TX_TIMEOUT_NONE;
	}

	sys_put_be24(timeout, buf);
	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_TX, buf, 3);
}

static int lr11xx_set_rx_duty_cycle(const struct device *dev,
				    uint32_t rx_ms, uint32_t sleep_ms)
{
	uint8_t buf[7];

	sys_put_be24(LR11XX_MS_TO_TIMEOUT(rx_ms), &buf[0]);
	sys_put_be24(LR11XX_MS_TO_TIMEOUT(sleep_ms), &buf[3]);
	/* Mode = RX mode, not CAD mode */
	buf[6] = 0;

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_RX_DUTY_CYCLE, buf, 7);
}

static int lr11xx_set_rx(const struct device *dev, bool continuous)
{
	uint32_t timeout = continuous ? LR11XX_RX_TIMEOUT_CONTINUOUS : LR11XX_RX_TIMEOUT_SINGLE;
	uint8_t buf[3];

	sys_put_be24(timeout, buf);
	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_RX, buf, 3);
}

static int lr11xx_get_rx_buffer_status(const struct device *dev,
				       uint8_t *payload_len, uint8_t *offset)
{
	uint8_t buf[2];
	int ret;

	ret = lora_lr_read_cmd(dev, LR11XX_CMD_GET_RX_BUFFER_STATUS, buf, 2);
	if (ret == 0) {
		*payload_len = buf[0];
		*offset = buf[1];
	}

	return ret;
}

static int lr11xx_get_packet_status(const struct device *dev,
				    int16_t *rssi, int8_t *snr)
{
	uint8_t buf[3];
	int ret;

	ret = lora_lr_read_cmd(dev, LR11XX_CMD_GET_PACKET_STATUS, buf, 3);
	if (ret == 0) {
		/* RSSI is -value/2 dBm */
		*rssi = -((int16_t)buf[0] >> 1);
		/* SNR is value/4 dB (signed) */
		*snr = ((int8_t)buf[1] + 2) >> 2;
	}

	return ret;
}

static int lr11xx_set_lf_clk(const struct device *dev, enum lr11xx_lf_clock clk)
{
	uint8_t buf = clk | (1U << 2);

	return lora_lr_write_cmd(dev, LR11XX_CMD_CONFIG_LF_CLOCK, &buf, 1);
}

static int lr11xx_configure_rf_switches(const struct device *dev)
{
	const struct lr11xx_config *config = dev->config;
	uint8_t buf[8] = { config->rfsw.enable, config->rfsw.standby, config->rfsw.rx,
		config->rfsw.tx, config->rfsw.tx_hp, config->rfsw.tx_hf, config->rfsw.gnss,
		config->rfsw.wifi };

	if (config->rfsw.enable == 0) {
		return 0;
	}

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_DIO_AS_RF_SWITCH, buf, 8);
}

static int lr11xx_set_rfsw_pulls_sleep(const struct device *dev, bool yes)
{
	uint8_t buf = yes ? 0x1 : 0x0;

	return lora_lr_write_cmd(dev, LR11XX_CMD_DRIVE_DIO_SLEEP_MODE, &buf, 1);
}

static int lr11xx_chip_init(const struct device *dev)
{
	const struct lr11xx_config *config = dev->config;
	uint8_t version_buf[4];
	uint16_t errors;
	int ret;

	/* Hardware reset */
	ret = lora_lr_reset(dev);
	if (ret < 0) {
		LOG_ERR("Reset failed: %d", ret);
		return ret;
	}

	/* Set standby mode */
	ret = lr11xx_set_standby(dev, LR11XX_STANDBY_RC);
	if (ret < 0) {
		LOG_ERR("Set standby failed: %d", ret);
		return ret;
	}

	ret = lr11xx_clear_errors(dev);
	if (ret != 0) {
		LOG_ERR("Failed clearing errors: %d", ret);
		return ret;
	}

	ret = lora_lr_read_cmd(dev, LR11XX_CMD_GET_VERSION, version_buf, 4);
	if (ret < 0) {
		LOG_ERR("Fetch version failed: %d", ret);
		return ret;
	}

	if (config->variant != version_buf[1]) {
		LOG_ERR("HW use case (%x) doesn't match variant configured (%x)",
			version_buf[1], config->variant);
		return -ENODEV;
	}

	/* Pre-0x303 version LR1110 */
	if ((version_buf[2] < 0x03 || (version_buf[2] == 0x3 && version_buf[3] < 0x03))
	    && config->variant == LR11XX_LR1110) {
		LOG_ERR("Please upgrade chip firmware: changing sync word is unsupported");
		return -ENODEV;
	}

	/* Set regulator mode */
	ret = lr11xx_set_regulator_mode(dev, config->use_dcdc ?
					LR11XX_REGULATOR_DCDC : LR11XX_REGULATOR_LDO);
	if (ret < 0) {
		LOG_ERR("Set regulator failed: %d", ret);
		return ret;
	}

	ret = lr11xx_configure_rf_switches(dev);
	if (ret < 0) {
		LOG_ERR("Configuring RF switches failed: %d", ret);
		return ret;
	}

	ret = lr11xx_set_lf_clk(dev, config->lf_clk);
	if (ret < 0) {
		LOG_ERR("Configuring LF clock failed: %d", ret);
		return ret;
	}

	ret = lr11xx_get_errors(dev, &errors);
	if (ret != 0) {
		LOG_ERR("Failed fetching errors: %d", ret);
		return ret;
	}

	if (errors != 0) {
		LOG_ERR("There were errors initializing: %x", errors);
		return -EIO;
	}

	/* Configure TCXO if enabled */
	if (config->tcxo_voltage < LR11XX_NO_TCXO) {
		ret = lr11xx_configure_tcxo(dev, config->tcxo_voltage,
					    config->tcxo_startup_delay_ms);
		if (ret < 0) {
			LOG_ERR("Set TCXO failed: %d", ret);
			return ret;
		}

		/* Run full calibration after TCXO setup */

		ret = lr11xx_clear_errors(dev);
		if (ret != 0) {
			LOG_ERR("Failed clearing errors: %d", ret);
			return ret;
		}

		ret = lr11xx_calibrate(dev, LR11XX_CALIBRATE_ALL);
		if (ret < 0) {
			LOG_ERR("Calibration failed: %d", ret);
			return ret;
		}

		ret = lr11xx_get_errors(dev, &errors);
		if (ret != 0) {
			LOG_ERR("Failed fetching errors: %d", ret);
			return ret;
		}

		if (errors != 0) {
			LOG_ERR("There were errors calibrating: %x", errors);
			return -EIO;
		}
	}

	/* Save power in sleep mode */
	ret = lr11xx_set_rfsw_pulls_sleep(dev, true);
	if (ret < 0) {
		LOG_ERR("Failed to set sleep pulls: %d", ret);
		return ret;
	}

	/* Set packet type to LoRa */
	ret = lr11xx_set_packet_type(dev, LR11XX_PACKET_TYPE_LORA);
	if (ret < 0) {
		LOG_ERR("Set packet type failed: %d", ret);
		return ret;
	}

	/* Configure IRQs on IRQ1: TX done, RX done, timeout */
	uint16_t irq_mask = LR11XX_IRQ_TX_DONE | LR11XX_IRQ_RX_DONE |
			    LR11XX_IRQ_RX_TX_TIMEOUT | LR11XX_IRQ_CRC_ERR;
	ret = lr11xx_set_dio_irq_params(dev, irq_mask, 0);
	if (ret < 0) {
		LOG_ERR("Set IRQ params failed: %d", ret);
		return ret;
	}

	/* Clear any pending IRQs */
	ret = lora_lr_status_cmd(dev, LR11XX_CMD_CLEAR_IRQ, LR11XX_IRQ_ALL, NULL, NULL);
	if (ret < 0) {
		LOG_ERR("Clear IRQ failed: %d", ret);
		return ret;
	}

#if CONFIG_LORA_LOG_LEVEL >= LOG_LEVEL_INF
	char *lr11x_str;

	switch (config->variant) {
	case LR11XX_LR1110:
		lr11x_str = "LR1110";
		break;
	case LR11XX_LR1120:
		lr11x_str = "LR1120";
		break;
	case LR11XX_LR1121:
		lr11x_str = "LR1121";
		break;
	default:
		lr11x_str = "Unknown LR11xx";
	};
	LOG_INF("%s initialized with HW version %x and FW version %x%02x", lr11x_str,
		version_buf[0], version_buf[2], version_buf[3]);
#endif
	return 0;
}

#ifdef CONFIG_PM_DEVICE
static void lr11xx_suspend(const struct device *dev)
{
	uint8_t cfg[5] = { LR11XX_SLEEP_WARM_START, 0x00, 0x00, 0x00, 0x00};
	int ret;

	(void)lora_lr_set_irq_callback(dev, NULL);

	/* No timeout, 32k is disabled so prevent waiting on XTAL */
	ret = lr11xx_set_lf_clk(dev, LR11XX_LF_CLOCK_RC);
	if (ret != 0) {
		LOG_ERR("Failed to set LF clock for sleep");
		return;
	}

	ret = lora_lr_write_cmd(dev, LR11XX_CMD_SET_SLEEP, cfg, sizeof(cfg));
	if (ret != 0) {
		LOG_ERR("Sleep failed: %d", ret);
	}
}

static int lr11xx_resume(const struct device *dev)
{
	const struct lr11xx_config *config = dev->config;
	int ret;

	ret = lora_lr_wakeup(dev);
	if (ret != 0) {
		return ret;
	}

	ret = lr11xx_set_lf_clk(dev, config->lf_clk);
	if (ret != 0) {
		LOG_ERR("Failed to restore LF clock");
		return ret;
	}

	/* Re-enable interrupt */
	return lora_lr_set_irq_callback(dev, lora_radio_irq);
}
#endif

static void lr11xx_idle(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static int lr11xx_stop(const struct device *dev, enum lora_radio_op op)
{
	if (op == LORA_RADIO_OP_RX_DUTY_CYCLE && lora_lr_is_busy(dev)) {
		(void)lora_lr_wakeup(dev);
	}

	return lr11xx_set_standby(dev, LR11XX_STANDBY_RC);
}

static int lr11xx_read_packet(const struct device *dev, uint32_t irq_status,
			      uint8_t *buf, uint8_t size, int16_t *rssi, int8_t *snr)
{
	uint8_t payload_len = 0, offset = 0;
	uint8_t len;
	int ret;

	ret = lr11xx_get_rx_buffer_status(dev, &payload_len, &offset);
	if (ret < 0) {
		LOG_ERR("Failed to get RX buffer status");
		return ret;
	}

	lr11xx_get_packet_status(dev, rssi, snr);

	if ((irq_status & LR11XX_IRQ_CRC_ERR) != 0) {
		LOG_WRN("CRC error");
		return -EIO;
	}

	len = MIN(payload_len, size);
	ret = lora_lr_read_buffer(dev, offset, buf, len);
	if (ret < 0) {
		LOG_ERR("Failed to read RX buffer");
		return ret;
	}

	LOG_DBG("RX done: %d bytes, RSSI=%d, SNR=%d", len, *rssi, *snr);

	return len;
}

static int lr11xx_get_and_clear_irq(const struct device *dev, uint32_t *irq)
{
	int ret;

	/*
	 * ClearIrq returns the flags as they were when the command was clocked in.
	 * A flag raised before the clear executes would be lost, but none of the
	 * enabled events can occur within that window of a handled one,
	 * while the probability of this in the first place is almost nil
	 * and a happenstance ultimately consequenceless.
	 */
	ret = lora_lr_status_cmd(dev, LR11XX_CMD_CLEAR_IRQ, LR11XX_IRQ_ALL, NULL, irq);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("IRQ status: 0x%08x", *irq);

	return 0;
}

static int lr11xx_configure_tx_params(const struct device *dev, int8_t power,
				      uint32_t frequency, uint8_t ramp_time)
{
	const struct lr11xx_config *config = dev->config;
	int8_t tx_power;
	uint8_t buf[4];
	int ret;

	if (config->variant == LR11XX_LR1121) {
		if (frequency > LR11XX_SUBGHZ_THRESHOLD) {
			tx_power = CLAMP(power, LR1121_MIN_POWER_HF, LR1121_MAX_POWER_HF);
			buf[0] = LR11XX_PA_HF;
			buf[1] = 0x0;
			buf[2] = LR1121_PA_DUTY_CYCLE_HF;
			buf[3] = 0x4;
		} else {
			tx_power = CLAMP(power, LR1121_MIN_POWER_LF, LR1121_MAX_POWER_LF);
			/* LP PA */
			if (tx_power <= LR1121_LF_PA_THRESHOLD) {
				buf[0] = LR11XX_PA_LP;
				buf[1] = 0x0;
				buf[2] = LR1121_PA_DUTY_CYCLE_LF;
				buf[3] = 0x4;
			/* HP PA */
			} else {
				buf[0] = LR11XX_PA_HP;
				buf[1] = 0x1;
				buf[2] = LR1121_PA_DUTY_CYCLE_LF;
				buf[3] = 0x7;
			}
		}
		ret = lora_lr_write_cmd(dev, LR11XX_CMD_SET_PA_CONFIG, buf, 4);
		if (ret < 0) {
			return ret;
		}
	} else {
		return -ENOTSUP;
	}

	buf[0] = (uint8_t)tx_power;
	buf[1] = ramp_time;

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_TX_PARAMS, buf, 2);
}

static int lr11xx_set_rx_boosted(const struct device *dev, bool boosted)
{
	uint8_t val = boosted ? 1U : 0U;

	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_RX_BOOSTED, &val, 1);
}

static int lr11xx_apply_lora_config(const struct device *dev, const void *cfg)
{
	const struct lr11xx_config *dev_cfg = dev->config;
	const struct lora_modem_config *config = cfg;
	const bool ldro = dev_cfg->force_ldro ?
		true : should_enable_ldro(config->datarate, config->bandwidth);
	struct lr11xx_data *data = dev->data;
	uint8_t bw_reg;
	int ret;

	/* Store configuration */
	memcpy(&data->config, config, sizeof(*config));

	if (config->frequency < LR11XX_SUBGHZ_THRESHOLD) {
		/* Run image calibration for frequency band when doing sub-GHz */
		ret = lr11xx_calibrate_image(dev, config->frequency);
		if (ret < 0) {
			return ret;
		}
	}

	/* Set RF frequency */
	ret = lr11xx_set_rf_frequency(dev, config->frequency);
	if (ret < 0) {
		return ret;
	}

	/* Configure PA and TX power based on chip variant and frequency */
	ret = lr11xx_configure_tx_params(dev, config->tx_power,
					 config->frequency,
					 LR11XX_RAMP_64_US);
	if (ret < 0) {
		return ret;
	}

	/* Set modulation parameters */
	ret = bandwidth_to_reg(config->bandwidth, &bw_reg);
	__ASSERT_NO_MSG(ret == 0);
	ret = lr11xx_set_modulation_params(dev,
					   config->datarate,
					   bw_reg,
					   config->coding_rate,
					   ldro);
	if (ret < 0) {
		return ret;
	}

	/* Set sync word */
	ret = lr11xx_set_sync_word(dev, config);
	if (ret < 0) {
		return ret;
	}

	ret = lr11xx_set_rx_boosted(dev, dev_cfg->rx_boosted);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("Config: freq=%u, SF=%d, BW=%d, CR=%d, power=%d",
		config->frequency, config->datarate, config->bandwidth,
		config->coding_rate, config->tx_power);

	return ret;
}

static int lr11xx_lora_config(const struct device *dev, const struct lora_modem_config *config)
{
	int ret;

	ret = lr11xx_validate_config(dev, config);
	if (ret < 0) {
		return ret;
	}

	return lora_radio_configure(dev, lr11xx_apply_lora_config, config);
}

static int lr11xx_tx_check(const struct device *dev, uint32_t data_len)
{
	struct lr11xx_data *data = dev->data;

	if (data->config.explicit_header_disable &&
	    data_len != data->config.implicit_packet_length) {
		return -EINVAL;
	}

	return 0;
}

static uint32_t lr11xx_lora_airtime(const struct device *dev, uint32_t data_len)
{
	const struct lr11xx_config *config = dev->config;
	struct lr11xx_data *data = dev->data;
	const bool ldro = config->force_ldro ?
		true : should_enable_ldro(data->config.datarate, data->config.bandwidth);
	uint32_t bw_hz;
	int ret;

	ret = bandwidth_to_hz(data->config.bandwidth, &bw_hz);
	__ASSERT_NO_MSG(ret == 0);

	return lora_radio_lora_airtime_ms(bw_hz, data->config.datarate,
				data->config.coding_rate, data->config.preamble_len,
				ldro,
				!data->config.explicit_header_disable,
				!data->config.packet_crc_disable, data_len);
}

static int lr11xx_send_packet(const struct device *dev, const uint8_t *data_buf, uint32_t data_len,
			      uint32_t timeout_ms)
{
	struct lr11xx_data *data = dev->data;
	int ret;

	/* Set packet parameters */
	ret = lr11xx_set_packet_params(dev,
		data->config.preamble_len,
		data->config.explicit_header_disable ?
		LR11XX_LORA_HEADER_IMPLICIT : LR11XX_LORA_HEADER_EXPLICIT,
		data_len,
		data->config.packet_crc_disable ?
		LR11XX_LORA_CRC_OFF : LR11XX_LORA_CRC_ON,
		data->config.iq_inverted ?
		LR11XX_LORA_IQ_INVERTED : LR11XX_LORA_IQ_STANDARD);
	if (ret < 0) {
		return ret;
	}

	/* Write payload to buffer */
	ret = lora_lr_write_buffer(dev, data_buf, data_len);
	if (ret < 0) {
		return ret;
	}

	/* Start transmission with airtime + margin */
	return lr11xx_set_tx(dev, timeout_ms);
}

static int lr11xx_rx_prepare(const struct device *dev)
{
	struct lr11xx_data *data = dev->data;
	int ret;

	/* Set packet parameters for variable length reception */
	ret = lr11xx_set_packet_params(dev,
		data->config.preamble_len,
		data->config.explicit_header_disable ?
		LR11XX_LORA_HEADER_IMPLICIT : LR11XX_LORA_HEADER_EXPLICIT,
		data->config.explicit_header_disable ?
		data->config.implicit_packet_length : LORA_LR_MAX_PAYLOAD_LEN,
		data->config.packet_crc_disable ?
		LR11XX_LORA_CRC_OFF : LR11XX_LORA_CRC_ON,
		data->config.iq_inverted ?
		LR11XX_LORA_IQ_INVERTED : LR11XX_LORA_IQ_STANDARD);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static int lr11xx_get_rssi_inst(const struct device *dev, int16_t *rssi)
{
	uint8_t buf[1];
	int ret;

	ret = lora_lr_read_cmd(dev, LR11XX_CMD_GET_RSSI_INST, buf, 1);
	if (ret == 0) {
		/* RSSI is -value/2 dBm */
		*rssi = -((int16_t)buf[0] >> 1);
	}

	return ret;
}

static int lr11xx_start_cw(const struct device *dev, uint32_t frequency, int8_t tx_power)
{
	int ret;

	/* Set frequency */
	ret = lr11xx_set_rf_frequency(dev, frequency);
	if (ret < 0) {
		return ret;
	}

	/* Set PA config and TX power */
	ret = lr11xx_configure_tx_params(dev, tx_power, frequency, LR11XX_RAMP_64_US);
	if (ret < 0) {
		return ret;
	}

	/* Start CW transmission */
	return lora_lr_write_cmd(dev, LR11XX_CMD_SET_TX_CONTINUOUS_WAVE, NULL, 0);
}


static const struct lora_radio_ops lr11xx_radio_ops = {
	.irq_tx_done = LR11XX_IRQ_TX_DONE,
	.irq_rx_done = LR11XX_IRQ_RX_DONE,
	.irq_timeout = LR11XX_IRQ_RX_TX_TIMEOUT,
	.rx_continuous = true,
	.idle = lr11xx_idle,
	.stop = lr11xx_stop,
	.irq_get = lr11xx_get_and_clear_irq,
	.irq_rearm = lora_lr_irq_enable,
	.tx_check = lr11xx_tx_check,
	.tx_start = lr11xx_send_packet,
	.rx_prepare = lr11xx_rx_prepare,
	.rx_start = lr11xx_set_rx,
	.rx_duty_cycle_start = lr11xx_set_rx_duty_cycle,
	.rx_read = lr11xx_read_packet,
	.cw_start = lr11xx_start_cw,
	.airtime = lr11xx_lora_airtime,
	.rssi = lr11xx_get_rssi_inst,
};

static DEVICE_API(lora, lr11xx_lora_api) = {
	.config = lr11xx_lora_config,
	.send = lora_radio_send,
	.send_async = lora_radio_send_async,
	.recv = lora_radio_recv,
	.recv_async = lora_radio_recv_async,
	.recv_duty_cycle = lora_radio_recv_duty_cycle,
	.recv_duty_cycle_async = lora_radio_recv_duty_cycle_async,
	.airtime = lora_radio_airtime,
	.test_cw = lora_radio_test_cw,
	.rssi = lora_radio_rssi,
};

#ifdef CONFIG_PM_DEVICE
static int lr11xx_pm_action(const struct device *dev,
			    enum pm_device_action action)
{
	if (!k_can_yield()) {
		return -ENOTSUP;
	}

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		lr11xx_suspend(dev);
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		return lr11xx_resume(dev);
	default:
		return -ENOTSUP;
	}
}
#endif

static int lr11xx_init(const struct device *dev)
{
	int ret;

	/* Initialize data structures */
	lora_radio_init(dev);

	/* Initialize HAL */
	ret = lora_lr_init(dev);
	if (ret < 0) {
		LOG_ERR("HAL init failed: %d", ret);
		return ret;
	}

	/* Initialize chip */
	ret = lr11xx_chip_init(dev);
	if (ret < 0) {
		LOG_ERR("Chip init failed: %d", ret);
		return ret;
	}

	ret = lora_lr_set_irq_callback(dev, lora_radio_irq);
	if (ret < 0) {
		LOG_ERR("IRQ callback setup failed: %d", ret);
		return ret;
	}

	ret = pm_device_runtime_enable(dev);
	if (ret < 0) {
		LOG_ERR("Runtime PM enable failed: %d", ret);
	}

	return ret;
}

#define LR11XX_INIT(inst, _variant)								\
	static struct lr11xx_data lr11xx_data_##inst;						\
												\
	static const struct lr11xx_config lr11xx_config_##inst = {				\
		.common = { .ops = &lr11xx_radio_ops },						\
		.hal.generation = LORA_GEN_3,							\
		.hal.spi = SPI_DT_SPEC_INST_GET(inst,						\
					    SPI_WORD_SET(8) | SPI_TRANSFER_MSB),		\
		.hal.reset = GPIO_DT_SPEC_INST_GET(inst, reset_gpios),				\
		.hal.busy = GPIO_DT_SPEC_INST_GET(inst, busy_gpios),				\
		.hal.irq = GPIO_DT_SPEC_INST_GET(inst, irq_gpios),				\
		.variant = _variant,								\
		.lf_clk = DT_INST_ENUM_IDX(inst, lf_clk),					\
		.tcxo_voltage = DT_INST_ENUM_IDX(inst, tcxo_voltage),				\
		.tcxo_startup_delay_ms = DT_INST_PROP(inst, tcxo_power_startup_delay_ms),	\
		.rfsw.enable = DT_INST_PROP(inst, rfsw_enable),					\
		.rfsw.standby = DT_INST_PROP(inst, rfsw_standby),				\
		.rfsw.rx = DT_INST_PROP(inst, rfsw_rx),						\
		.rfsw.tx = DT_INST_PROP(inst, rfsw_tx),						\
		.rfsw.tx_hp = DT_INST_PROP(inst, rfsw_tx_hp),					\
		.rfsw.tx_hf = DT_INST_PROP(inst, rfsw_tx_hf),					\
		.rfsw.wifi = DT_INST_PROP(inst, rfsw_wifi),					\
		.rfsw.gnss = DT_INST_PROP(inst, rfsw_gnss),					\
		.use_dcdc = DT_INST_PROP(inst, use_dcdc),					\
		.force_ldro = DT_INST_PROP(inst, force_ldro),					\
		.rx_boosted = DT_INST_PROP(inst, rx_boosted),					\
	};											\
												\
	PM_DEVICE_DT_INST_DEFINE(inst, lr11xx_pm_action);					\
												\
	DEVICE_DT_INST_DEFINE(inst, lr11xx_init, PM_DEVICE_DT_INST_GET(inst),			\
			      &lr11xx_data_##inst, &lr11xx_config_##inst,			\
			      POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,				\
			      &lr11xx_lora_api);

#define DT_DRV_COMPAT semtech_lr1121
DT_INST_FOREACH_STATUS_OKAY_VARGS(LR11XX_INIT, LR11XX_LR1121)
#undef DT_DRV_COMPAT

/* Check the struct translation */
BUILD_ASSERT(offsetof(struct lr11xx_config, common) == 0);
BUILD_ASSERT(offsetof(struct lr11xx_data, common) == 0);
BUILD_ASSERT(offsetof(struct lr11xx_config, hal) ==
	     offsetof(struct lora_lr_hal_config_parent, hal));
BUILD_ASSERT(offsetof(struct lr11xx_data, hal) ==
	     offsetof(struct lora_lr_hal_data_parent, hal));
