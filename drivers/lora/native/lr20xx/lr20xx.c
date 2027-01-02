/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/byteorder.h>

#include "lr20xx.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(lr20xx, CONFIG_LORA_LOG_LEVEL);

/* LR20xx does not restrict bandwidths to bands */
static int bandwidth_to_reg(enum lora_signal_bandwidth bw, uint8_t *reg)
{
	switch (bw) {
	case BW_31_KHZ:
		*reg = LR20XX_LORA_BW_31_25;
		return 0;
	case BW_41_KHZ:
		*reg = LR20XX_LORA_BW_41_67;
		return 0;
	case BW_62_KHZ:
		*reg = LR20XX_LORA_BW_62_5;
		return 0;
	case BW_83_KHZ:
		*reg = LR20XX_LORA_BW_83_34;
		return 0;
	case BW_100_KHZ:
		*reg = LR20XX_LORA_BW_101_5625;
		return 0;
	case BW_125_KHZ:
		*reg = LR20XX_LORA_BW_125;
		return 0;
	case BW_200_KHZ:
		*reg = LR20XX_LORA_BW_203_125;
		return 0;
	case BW_250_KHZ:
		*reg = LR20XX_LORA_BW_250;
		return 0;
	case BW_400_KHZ:
		*reg = LR20XX_LORA_BW_406_25;
		return 0;
	case BW_500_KHZ:
		*reg = LR20XX_LORA_BW_500;
		return 0;
	case BW_800_KHZ:
		*reg = LR20XX_LORA_BW_812_5;
		return 0;
	case BW_1000_KHZ:
		*reg = LR20XX_LORA_BW_1000;
		return 0;
	default:
		return -EINVAL;
	}
}

static int bandwidth_to_hz(enum lora_signal_bandwidth bw, uint32_t *bw_hz)
{
	switch (bw) {
	case BW_31_KHZ:
		*bw_hz = 31250;
		return 0;
	case BW_41_KHZ:
		*bw_hz = 41667;
		return 0;
	case BW_62_KHZ:
		*bw_hz = 62500;
		return 0;
	case BW_83_KHZ:
		*bw_hz = 83333;
		return 0;
	case BW_100_KHZ:
		*bw_hz = 101562;
		return 0;
	case BW_125_KHZ:
		*bw_hz = 125000;
		return 0;
	case BW_200_KHZ:
		*bw_hz = 203125;
		return 0;
	case BW_250_KHZ:
		*bw_hz = 250000;
		return 0;
	case BW_400_KHZ:
		*bw_hz = 406250;
		return 0;
	case BW_500_KHZ:
		*bw_hz = 500000;
		return 0;
	case BW_800_KHZ:
		*bw_hz = 812500;
		return 0;
	case BW_1000_KHZ:
		*bw_hz = 1000000;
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

static int lr20xx_validate_config(const struct device *dev, const struct lora_modem_config *config)
{
	const struct lr20xx_config *cfg = dev->config;
	uint8_t bw_reg;

	if (config->frequency > LR20XX_SUBGHZ_THRESHOLD && cfg->variant == LR20XX_LR2012) {
		LOG_ERR("Frequency too high for LR2012");
		return -EINVAL;
	}

	if (bandwidth_to_reg(config->bandwidth, &bw_reg) < 0) {
		LOG_ERR("Unsupported bandwidth: %d kHz", config->bandwidth);
		return -EINVAL;
	}

	return 0;
}

static int lr20xx_set_standby(const struct device *dev, uint8_t mode)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_STANDBY, &mode, 1);
}

static int lr20xx_set_regulator_mode(const struct device *dev, uint8_t mode)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_REGULATOR_MODE, &mode, 1);
}

static int lr20xx_set_packet_type(const struct device *dev, uint8_t type)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_PACKET_TYPE, &type, 1);
}

static int lr20xx_set_dio_irq_params(const struct device *dev, uint8_t dio, uint32_t irq_mask)
{
	uint8_t buf[LR20XX_IRQ_SIZE + 1];

	buf[0] = dio;
	sys_put_be32(irq_mask, &buf[1]);

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_DIO_IRQ, buf, LR20XX_IRQ_SIZE + 1);
}

static int lr20xx_clear_irq_status(const struct device *dev, uint32_t mask)
{
	uint8_t buf[LR20XX_IRQ_SIZE];

	sys_put_be32(mask, buf);
	return lora_lr_write_cmd(dev, LR20XX_CMD_CLEAR_IRQ, buf, LR20XX_IRQ_SIZE);
}

static int lr20xx_clear_errors(const struct device *dev)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_CLEAR_ERRORS, NULL, 0);
}

static int lr20xx_get_errors(const struct device *dev, uint16_t *errors)
{
	uint8_t buf[2];
	int ret;

	ret = lora_lr_read_cmd(dev, LR20XX_CMD_GET_ERRORS, buf, 2);
	if (ret != 0) {
		return ret;
	}

	*errors = (uint16_t)buf[0] << 8 | (uint16_t)buf[1];

	return ret;
}

static int lr20xx_configure_tcxo(const struct device *dev, enum lr20xx_tcxo_voltages voltage,
				 uint32_t timeout_ms)
{
	uint32_t timeout = timeout_ms * 32000U;
	uint8_t buf[5];

	buf[0] = voltage;
	sys_put_be32(timeout, &buf[1]);

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_TCXO_MODE, buf, 5);
}

static int lr20xx_calibrate(const struct device *dev, uint8_t mask)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_CALIBRATE, &mask, 1);
}

/* When no arguments are provided to this command, it calibrates for the currently configured
 * frequency and RX path.
 */
static int lr20xx_calibrate_frontend(const struct device *dev)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_CALIBRATE_FRONTEND, NULL, 0);
}

static int lr20xx_set_rf_frequency(const struct device *dev, uint32_t freq)
{
	uint8_t buf[4];

	sys_put_be32(freq, buf);

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_RF_FREQUENCY, buf, 4);
}

static int lr20xx_set_retained_reg(const struct device *dev, uint8_t slot, uint32_t addr)
{
	uint8_t buf[4];

	buf[0] = slot;
	sys_put_be24(addr, &buf[1]);

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_RETAIN_REG, buf, 4);
}

static int lr20xx_set_extended_rx_bandwidth(const struct device *dev, bool en)
{
	uint8_t buf[11];
	int ret;

	sys_put_be24(LR20XX_EXTENDED_RX_BANDWIDTH_ADDR, buf);
	sys_put_be32(LR20XX_EXTENDED_RX_BANDWIDTH_MASK, &buf[3]);
	sys_put_be32(((en ? 1U : 0U) << LR20XX_EXTENDED_RX_BANDWIDTH_OFF), &buf[7]);

	ret = lora_lr_write_cmd(dev, LR20XX_CMD_RMW_REGMEM, buf, 11);
	if (ret != 0) {
		return ret;
	}

	return lr20xx_set_retained_reg(dev, LR20XX_EXTENDED_RX_BANDWIDTH_RETAIN_ID,
				       LR20XX_EXTENDED_RX_BANDWIDTH_ADDR);
}

static int lr20xx_config_lora_modulation(const struct device *dev,
					 uint8_t sf, uint8_t bw, uint8_t cr,
					 bool ldro)
{
	uint8_t buf[2] = { bw | (sf << 4U), (ldro ? 1U : 0) | (cr << 4U) };

	return lora_lr_write_cmd(dev, LR20XX_CMD_CONFIG_LORA_MODULATION, buf, 2);
}

static int lr20xx_config_lora_packet(const struct device *dev,
				     uint16_t preamble_len, uint8_t payload_len,
				     bool implicit_header, bool crc, bool invert_iq)
{
	uint8_t buf[4];

	sys_put_be16(preamble_len, &buf[0]);
	buf[2] = payload_len;
	buf[3] = (invert_iq ? BIT(0U) : 0U) | (crc ? BIT(1U) : 0U)
		| (implicit_header ? BIT(2U) : 0U);

	return lora_lr_write_cmd(dev, LR20XX_CMD_CONFIG_LORA_PACKET, buf, 4);
}

static int lr20xx_set_sync_word(const struct device *dev, const struct lora_modem_config *config)
{
	uint8_t sync_word;

	if (config->sync_word != 0) {
		sync_word = config->sync_word;
	} else {
		sync_word = config->public_network ? LR20XX_LORA_SYNC_WORD_PUBLIC
						   : LR20XX_LORA_SYNC_WORD_PRIVATE;
	}

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_LORA_SYNCWORD, &sync_word, 1);
}

static int lr20xx_set_tx(const struct device *dev, uint32_t timeout_ms)
{
	uint32_t timeout = LR20XX_MS_TO_TIMEOUT(timeout_ms);
	uint8_t buf[3];

	if (timeout == LR20XX_TX_TIMEOUT_MAX) {
		timeout = LR20XX_TX_TIMEOUT_NONE;
	}

	sys_put_be24(timeout, buf);
	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_TX, buf, 3);
}

static int lr20xx_set_rx_duty_cycle(const struct device *dev, uint32_t rx_ms, uint32_t sleep_ms)
{
	/* Unlike LR11xx, the second period is the whole cycle instead of the sleep time */
	const uint32_t cycle_ms = (sleep_ms > UINT32_MAX - rx_ms) ? UINT32_MAX : rx_ms + sleep_ms;
	uint8_t buf[7];

	sys_put_be24(LR20XX_MS_TO_TIMEOUT(rx_ms), &buf[0]);
	sys_put_be24(LR20XX_MS_TO_TIMEOUT(cycle_ms), &buf[3]);
	/* Mode = RX mode, not CAD mode */
	buf[6] = 0;

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_RX_DUTY_CYCLE, buf, 7);
}

static int lr20xx_set_rx(const struct device *dev, bool continuous)
{
	const uint32_t timeout = continuous ?
		LR20XX_RX_TIMEOUT_CONTINUOUS : LR20XX_RX_TIMEOUT_SINGLE;
	uint8_t buf[3];
	uint8_t stats[2];
	int ret;

	/* Unlike LR11xx and SX126x, restarting RX when RX is already ongoing can be an error.
	 * This happens in the async path after a failed packet, which does not end the
	 * continuous reception.
	 */
	if (continuous) {
		ret = lora_lr_read_status(dev, stats, NULL);
		if (ret < 0) {
			return ret;
		}

		if (LR20XX_STAT2_MODE_GET(stats[1]) == LR20XX_STAT2_MODE_RX) {
			return 0;
		}
	}

	sys_put_be24(timeout, buf);
	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_RX, buf, 3);
}

static int lr20xx_get_lora_packet_status(const struct device *dev, uint8_t *payload_len,
					 int16_t *rssi, int8_t *snr, int32_t *frequency_offset)
{
	uint8_t buf[9];
	int ret;

	ret = lora_lr_read_cmd(dev, LR20XX_CMD_GET_LORA_PACKET_STATUS, buf, 9);
	if (ret == 0) {
		/* rssi_signal_pkt(8:1): upper 8 bits of the 9-bit half-dB value,
		 * i.e. already -dBm in 1 dB steps (LSB in buf[5] bit 0 ignored)
		 */
		*rssi = -((int16_t)buf[4]);
		/* SNR is value/4 dB (signed) */
		*snr = ((int8_t)buf[2]) >> 2;
		*payload_len = buf[1];
		*frequency_offset = sign_extend(sys_get_be24(&buf[6]), 23);
	}

	return ret;
}

static int lr20xx_get_fifo_len(const struct device *dev, uint16_t *len)
{
	uint8_t buf[2];
	int ret;

	ret = lora_lr_read_cmd(dev, LR20XX_CMD_GET_FIFO_RX_CNT, buf, 2);
	if (ret == 0) {
		*len = sys_get_be16(buf);
	}

	return ret;
}

static int lr20xx_set_lf_clk(const struct device *dev, enum lr20xx_lf_clock clk)
{
	uint8_t buf = clk;

	return lora_lr_write_cmd(dev, LR20XX_CMD_CONFIG_LF_CLOCK, &buf, 1);
}

static int lr20xx_configure_rf_switches(const struct device *dev)
{
	const struct lr20xx_config *config = dev->config;
	uint8_t buf[2];
	int ret;
	size_t off;

	for (size_t i = LR20XX_DIO_START; i <= LR20XX_DIO_END; i++) {
		off = i - LR20XX_DIO_START;
		if (config->dio_functions[off] == LR20XX_DIO_FUNCTION_RFSW) {
			buf[0] = i;
			buf[1] = 0;
			if ((config->rfsw.standby & BIT(off)) != 0) {
				buf[1] |= LR20XX_DIO_RFSW_STANDBY;
			}
			if ((config->rfsw.rx_lf & BIT(off)) != 0) {
				buf[1] |= LR20XX_DIO_RFSW_RX_LF;
			}
			if ((config->rfsw.tx_lf & BIT(off)) != 0) {
				buf[1] |= LR20XX_DIO_RFSW_TX_LF;
			}
			if ((config->rfsw.rx_hf & BIT(off)) != 0) {
				buf[1] |= LR20XX_DIO_RFSW_RX_HF;
			}
			if ((config->rfsw.tx_hf & BIT(off)) != 0) {
				buf[1] |= LR20XX_DIO_RFSW_TX_HF;
			}

			ret = lora_lr_write_cmd(dev, LR20XX_CMD_SET_DIO_RFSW, buf, 2);
			if (ret != 0) {
				LOG_ERR("Failed to configure RF switch DIO %d: %d", i, ret);
				return ret;
			}
		}
	}

	return 0;
}

static int lr20xx_configure_dios(const struct device *dev)
{
	const struct lr20xx_config *config = dev->config;
	uint8_t buf[2];
	int ret;
	size_t off;

	for (size_t i = LR20XX_DIO_START; i <= LR20XX_DIO_END; i++) {
		off = i - LR20XX_DIO_START;
		buf[0] = i;
		buf[1] = (config->dio_functions[off] << 4U) | config->dio_sleep_pulls[off];

		ret = lora_lr_write_cmd(dev, LR20XX_CMD_SET_DIO_FUNCTION, buf, 2);
		if (ret != 0) {
			LOG_ERR("Failed to configure DIO %d: %d", i, ret);
			return ret;
		}
	}

	return 0;
}

static int lr20xx_clear_rx_fifo(const struct device *dev)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_CLEAR_FIFO_RX, NULL, 0);
}

static int lr20xx_clear_tx_fifo(const struct device *dev)
{
	return lora_lr_write_cmd(dev, LR20XX_CMD_CLEAR_FIFO_TX, NULL, 0);
}

static int lr20xx_chip_init(const struct device *dev)
{
	const struct lr20xx_config *config = dev->config;
	uint8_t version_buf[2];
	uint16_t errors;
	int ret;

	/* Hardware reset */
	ret = lora_lr_reset(dev);
	if (ret < 0) {
		LOG_ERR("Reset failed: %d", ret);
		return ret;
	}

	/* Set standby mode */
	ret = lr20xx_set_standby(dev, LR20XX_STANDBY_RC);
	if (ret < 0) {
		LOG_ERR("Set standby failed: %d", ret);
		return ret;
	}

	ret = lr20xx_clear_errors(dev);
	if (ret != 0) {
		LOG_ERR("Failed clearing errors: %d", ret);
		return ret;
	}

	ret = lora_lr_read_cmd(dev, LR20XX_CMD_GET_VERSION, version_buf, 2);
	if (ret < 0) {
		LOG_ERR("Fetch version failed: %d", ret);
		return ret;
	}

	if ((version_buf[0] != LR20XX_VERSION_LR2021 && config->variant == LR20XX_LR2021)
	    || (version_buf[0] != LR20XX_VERSION_LR20X2 && config->variant != LR20XX_LR2021)) {
		LOG_ERR("Major FW version (%x) doesn't match variant configured", version_buf[0]);
		return -ENODEV;
	}

	/* Set regulator mode */
	ret = lr20xx_set_regulator_mode(dev, config->use_simo ?
					LR20XX_REGULATOR_SIMO_NORMAL : LR20XX_REGULATOR_LDO);
	if (ret < 0) {
		LOG_ERR("Set regulator failed: %d", ret);
		return ret;
	}

	ret = lr20xx_configure_dios(dev);
	if (ret < 0) {
		return ret;
	}

	ret = lr20xx_configure_rf_switches(dev);
	if (ret < 0) {
		return ret;
	}

	ret = lr20xx_set_lf_clk(dev, config->lf_clk);
	if (ret < 0) {
		LOG_ERR("Configuring LF clock failed: %d", ret);
		return ret;
	}

	ret = lr20xx_get_errors(dev, &errors);
	if (ret != 0) {
		LOG_ERR("Failed fetching errors: %d", ret);
		return ret;
	}

	if (errors != 0) {
		LOG_ERR("There were errors initializing: %x", errors);
		return -EIO;
	}

	/* Configure TCXO if enabled */
	if (config->tcxo_voltage < LR20XX_NO_TCXO) {
		ret = lr20xx_configure_tcxo(dev, config->tcxo_voltage,
					    config->tcxo_startup_delay_ms);
		if (ret < 0) {
			LOG_ERR("Set TCXO failed: %d", ret);
			return ret;
		}

		ret = lr20xx_clear_errors(dev);
		if (ret != 0) {
			LOG_ERR("Failed clearing errors: %d", ret);
			return ret;
		}

		ret = lr20xx_calibrate(dev, LR20XX_CALIBRATE_ALL);
		if (ret < 0) {
			LOG_ERR("Calibration failed: %d", ret);
			return ret;
		}

		ret = lr20xx_get_errors(dev, &errors);
		if (ret != 0) {
			LOG_ERR("Failed fetching errors: %d", ret);
			return ret;
		}

		if (errors != 0) {
			LOG_ERR("There were errors calibrating: %x", errors);
			return -EIO;
		}
	}

	/* Set packet type to LoRa */
	ret = lr20xx_set_packet_type(dev, LR20XX_PACKET_TYPE_LORA);
	if (ret < 0) {
		LOG_ERR("Set packet type failed: %d", ret);
		return ret;
	}

	/* Configure IRQs on IRQ1: TX done, RX done, timeout */
	uint32_t irq_mask = LR20XX_IRQ_TX_DONE | LR20XX_IRQ_RX_DONE |
			    LR20XX_IRQ_TIMEOUT | LR20XX_IRQ_CRC_ERR;
	ret = lr20xx_set_dio_irq_params(dev, config->irq_dio, irq_mask);
	if (ret < 0) {
		LOG_ERR("Set IRQ params failed: %d", ret);
		return ret;
	}

	/* Clear any pending IRQs */
	ret = lr20xx_clear_irq_status(dev, LR20XX_IRQ_ALL);
	if (ret < 0) {
		LOG_ERR("Clear IRQ failed: %d", ret);
		return ret;
	}

#if CONFIG_LORA_LOG_LEVEL >= LOG_LEVEL_INF
	const char *lr20x_str;

	switch (config->variant) {
	case LR20XX_LR2012:
		lr20x_str = "LR2012";
		break;
	case LR20XX_LR2022:
		lr20x_str = "LR2022";
		break;
	case LR20XX_LR2021:
		lr20x_str = "LR2021";
		break;
	default:
		lr20x_str = "Unknown LR20xx";
	}
	LOG_INF("%s initialized with FW version %x%02x", lr20x_str, version_buf[0], version_buf[1]);
#endif
	return 0;
}

#ifdef CONFIG_PM_DEVICE
static void lr20xx_suspend(const struct device *dev)
{
	const uint8_t cfg[5] = { LR20XX_SLEEP_WARM_START, 0x00, 0x00, 0x00, 0x00 };
	int ret;

	(void)lora_lr_set_irq_callback(dev, NULL);

	ret = lora_lr_write_cmd(dev, LR20XX_CMD_SET_SLEEP, cfg, sizeof(cfg));
	if (ret != 0) {
		LOG_ERR("Sleep failed: %d", ret);
	}
}

static int lr20xx_resume(const struct device *dev)
{
	int ret;

	ret = lora_lr_wakeup(dev);
	if (ret != 0) {
		return ret;
	}

	/* Re-enable interrupt */
	return lora_lr_set_irq_callback(dev, lora_radio_irq);
}
#endif

static void lr20xx_idle(const struct device *dev)
{
	ARG_UNUSED(dev);
}

static int lr20xx_stop(const struct device *dev, enum lora_radio_op op)
{
	/*
	 * During duty cycle the BUSY pin stays asserted even in the
	 * sleep phase. Wake the radio first so the standby command
	 * can go through immediately.
	 */
	if (op == LORA_RADIO_OP_RX_DUTY_CYCLE && lora_lr_is_busy(dev)) {
		(void)lora_lr_wakeup(dev);
	}

	return lr20xx_set_standby(dev, LR20XX_STANDBY_RC);
}

static int lr20xx_read_packet(const struct device *dev, uint32_t irq_status,
			      uint8_t *buf, uint8_t size, int16_t *rssi, int8_t *snr)
{
	const struct lr20xx_data *data = dev->data;
	int32_t frequency_offset = 0;
	uint8_t payload_len = 0;
	uint16_t fifo_len = 0;
	uint32_t bw_hz;
	int ret;

	ret = lr20xx_get_lora_packet_status(dev, &payload_len, rssi, snr, &frequency_offset);
	if (ret < 0) {
		LOG_ERR("Failed to get packet status");
		goto out_err;
	}

	ret = lr20xx_get_fifo_len(dev, &fifo_len);
	if (ret < 0) {
		LOG_ERR("Failed to get FIFO cnt");
		goto out_err;
	}

	if (bandwidth_to_hz(data->config.bandwidth, &bw_hz) == 0 &&
	    abs(frequency_offset) > (bw_hz >> 3U)) {
		LOG_WRN_RATELIMIT(
			"Packet received with over 12.5%% (%u Hz) of frequency deviation (%d Hz)",
			(bw_hz >> 3U), frequency_offset);
	}

	if (payload_len > size) {
		LOG_ERR("Packet of %u bytes exceeds buffer (%u)", payload_len, size);
		ret = -EMSGSIZE;
		goto out_err;
	}

	if (fifo_len != payload_len) {
		LOG_WRN("RX FIFO holds %u bytes for a %u byte packet, dropping", fifo_len,
			payload_len);
		ret = -EIO;
		goto out_err;
	}

	/* Always read the payload, to empty the FIFO */
	ret = lora_lr_read_fifo(dev, buf, payload_len);
	if (ret < 0) {
		LOG_ERR("Failed to read RX FIFO");
		goto out_err;
	}

	if ((irq_status & LR20XX_IRQ_CRC_ERR) != 0) {
		LOG_WRN("CRC error with a frequency offset of %d Hz", frequency_offset);
		return -EIO;
	}

	LOG_DBG("RX done: %d bytes, RSSI=%d, SNR=%d, Frequency offset=%d",
		payload_len, *rssi, *snr, frequency_offset);

	return payload_len;

out_err:
	(void)lr20xx_clear_rx_fifo(dev);

	return ret;
}

static int lr20xx_get_and_clear_irq(const struct device *dev, uint32_t *irq)
{
	uint8_t buf[LR20XX_IRQ_SIZE];
	int ret;

	/* One command, so nothing raised in between can be lost */
	ret = lora_lr_read_cmd(dev, LR20XX_CMD_GET_AND_CLEAR_IRQ, buf, sizeof(buf));
	if (ret < 0) {
		return ret;
	}

	*irq = sys_get_be32(buf);

	LOG_DBG("IRQ status: 0x%08x", *irq);

	return 0;
}

static int lr20xx_configure_tx_params(const struct device *dev, int8_t power,
				      uint32_t frequency, uint8_t ramp_time)
{
	int8_t tx_power;
	uint8_t buf[3];
	int ret;

	if (frequency > LR20XX_SUBGHZ_THRESHOLD) {
		tx_power = CLAMP(power, (int8_t)LR20XX_MIN_POWER_HF, LR20XX_MAX_POWER_HF);
		buf[0] = LR20XX_PA_HF;
		buf[1] = (LR20XX_LF_PA_DUTY_CYCLE_HF << 4U) | LR20XX_LF_PA_SLICES_HF;
		buf[2] = LR20XX_HF_PA_DUTY_CYCLE_HF;
	} else {
		tx_power = CLAMP(power, (int8_t)LR20XX_MIN_POWER_LF, LR20XX_MAX_POWER_LF);
		buf[0] = LR20XX_PA_LF;
		buf[1] = (LR20XX_LF_PA_DUTY_CYCLE_LF << 4U) | LR20XX_LF_PA_SLICES_LF;
		buf[2] = LR20XX_HF_PA_DUTY_CYCLE_LF;
	}
	ret = lora_lr_write_cmd(dev, LR20XX_CMD_SET_PA_CONFIG, buf, 3);
	if (ret < 0) {
		return ret;
	}

	buf[0] = (uint8_t)LR20XX_VALUE_POWER_FROM_DBM(tx_power);
	buf[1] = ramp_time;

	return lora_lr_write_cmd(dev, LR20XX_CMD_CONFIG_TX, buf, 2);
}

static int lr20xx_set_rx_path(const struct device *dev, bool hf, bool rx_boosted)
{
	uint8_t buf[2] = { hf ? 1U : 0, rx_boosted ? 7U : (hf ? 4U : 0U) };

	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_RX_PATH, buf, 2);
}

static int lr20xx_apply_lora_config(const struct device *dev, const void *cfg)
{
	const struct lr20xx_config *dev_cfg = dev->config;
	const struct lora_modem_config *config = cfg;
	const bool ldro = dev_cfg->force_ldro ?
		true : should_enable_ldro(config->datarate, config->bandwidth);
	struct lr20xx_data *data = dev->data;
	uint8_t bw_reg;
	uint16_t errors;
	int ret;

	/* Store configuration */
	memcpy(&data->config, config, sizeof(*config));

	/* Set modulation parameters */
	ret = bandwidth_to_reg(config->bandwidth, &bw_reg);
	__ASSERT_NO_MSG(ret == 0);
	ret = lr20xx_config_lora_modulation(dev,
					    config->datarate,
					    bw_reg,
					    config->coding_rate,
					    ldro);
	if (ret < 0) {
		return ret;
	}

	/* Set RF frequency */
	ret = lr20xx_set_rf_frequency(dev, config->frequency);
	if (ret < 0) {
		return ret;
	}

	ret = lr20xx_set_rx_path(dev, config->frequency > LR20XX_SUBGHZ_THRESHOLD,
				 dev_cfg->rx_boosted);
	if (ret < 0) {
		return ret;
	}

	/* Set extended LoRa RX bandwidth from section 9.7 of the manual */
	ret = lr20xx_set_extended_rx_bandwidth(dev, dev_cfg->extended_rx_bandwidth);
	if (ret < 0) {
		return ret;
	}

	ret = lr20xx_clear_errors(dev);
	if (ret < 0) {
		return ret;
	}

	/* Run partial Calibration (required with a change of over 50 MHz or temperature changes) */
	ret = lr20xx_calibrate(dev, LR20XX_CALIBRATE_CHANGES);
	if (ret < 0) {
		return ret;
	}

	ret = lr20xx_get_errors(dev, &errors);
	if (ret != 0) {
		return ret;
	}

	if (errors != 0) {
		LOG_ERR("There were errors calibrating: %x", errors);
		return -EIO;
	}

	/* Run image calibration after setting frequency and RX Path */
	ret = lr20xx_calibrate_frontend(dev);
	if (ret < 0) {
		return ret;
	}

	ret = lr20xx_get_errors(dev, &errors);
	if (ret != 0) {
		return ret;
	}

	if (errors != 0) {
		LOG_ERR("There were errors calibrating frontend: %x", errors);
		return -EIO;
	}

	/* Configure PA and TX power based on chip variant and frequency */
	ret = lr20xx_configure_tx_params(dev, config->tx_power,
					 config->frequency,
					 LR20XX_RAMP_64_US);
	if (ret < 0) {
		return ret;
	}

	/* Set sync word */
	ret = lr20xx_set_sync_word(dev, config);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("Config: freq=%u, SF=%d, BW=%d, CR=%d, power=%d",
		config->frequency, config->datarate, config->bandwidth,
		config->coding_rate, config->tx_power);

	return 0;
}

static int lr20xx_lora_config(const struct device *dev, const struct lora_modem_config *config)
{
	int ret;

	ret = lr20xx_validate_config(dev, config);
	if (ret < 0) {
		return ret;
	}

	return lora_radio_configure(dev, lr20xx_apply_lora_config, config);
}

static int lr20xx_tx_check(const struct device *dev, uint32_t data_len)
{
	const struct lr20xx_data *data = dev->data;

	if (data->config.explicit_header_disable &&
	    data_len != data->config.implicit_packet_length) {
		return -EINVAL;
	}

	return 0;
}

static uint32_t lr20xx_lora_airtime(const struct device *dev, uint32_t data_len)
{
	const struct lr20xx_config *config = dev->config;
	const struct lr20xx_data *data = dev->data;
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

static int lr20xx_send_packet(const struct device *dev, const uint8_t *data_buf, uint32_t data_len,
			      uint32_t timeout_ms)
{
	const struct lr20xx_data *data = dev->data;
	int ret;

	ret = lr20xx_clear_tx_fifo(dev);
	if (ret < 0) {
		return ret;
	}

	/* Set packet parameters */
	ret = lr20xx_config_lora_packet(dev,
					data->config.preamble_len,
					data_len,
					data->config.explicit_header_disable,
					!data->config.packet_crc_disable,
					data->config.iq_inverted);
	if (ret < 0) {
		return ret;
	}

	/* Write payload to FIFO */
	ret = lora_lr_write_fifo(dev, data_buf, data_len);
	if (ret < 0) {
		return ret;
	}

	/* Start transmission with airtime + margin */
	return lr20xx_set_tx(dev, timeout_ms);
}

static int lr20xx_rx_prepare(const struct device *dev)
{
	const struct lr20xx_data *data = dev->data;
	int ret;

	ret = lr20xx_clear_rx_fifo(dev);
	if (ret < 0) {
		return ret;
	}

	/* Set packet parameters for variable length reception */
	return lr20xx_config_lora_packet(dev,
		data->config.preamble_len,
		data->config.explicit_header_disable ?
		data->config.implicit_packet_length : LR20XX_LORA_ANY_PAYLOAD_LENGTH,
		data->config.explicit_header_disable,
		!data->config.packet_crc_disable,
		data->config.iq_inverted);
}

static int lr20xx_get_rssi_inst(const struct device *dev, int16_t *rssi)
{
	uint8_t buf[1];
	int ret;

	/* Byte 3 covers 0.5dB and is optional */
	ret = lora_lr_read_cmd(dev, LR20XX_CMD_GET_RSSI_INST, buf, 1);
	if (ret == 0) {
		/* Upper 8 bits of the 9-bit half-dB value, i.e. already -dBm */
		*rssi = -((int16_t)buf[0]);
	}

	return ret;
}

static int lr20xx_start_cw(const struct device *dev, uint32_t frequency, int8_t tx_power)
{
	const struct lr20xx_config *config = dev->config;
	const uint8_t mode = LR20XX_TX_TEST_CONTINUOUS_WAVE;
	int ret;

	if (frequency > LR20XX_SUBGHZ_THRESHOLD && config->variant == LR20XX_LR2012) {
		LOG_ERR("Frequency too high for LR2012");
		return -EINVAL;
	}

	/* Set frequency */
	ret = lr20xx_set_rf_frequency(dev, frequency);
	if (ret < 0) {
		return ret;
	}

	/* Set PA config and TX power */
	ret = lr20xx_configure_tx_params(dev, tx_power, frequency, LR20XX_RAMP_64_US);
	if (ret < 0) {
		return ret;
	}

	/* Start CW transmission */
	return lora_lr_write_cmd(dev, LR20XX_CMD_SET_TX_TEST, &mode, 1);
}

static const struct lora_radio_ops lr20xx_radio_ops = {
	.irq_tx_done = LR20XX_IRQ_TX_DONE,
	.irq_rx_done = LR20XX_IRQ_RX_DONE,
	.irq_timeout = LR20XX_IRQ_TIMEOUT,
	.rx_continuous = true,
	.idle = lr20xx_idle,
	.stop = lr20xx_stop,
	.irq_get = lr20xx_get_and_clear_irq,
	.irq_rearm = lora_lr_irq_enable,
	.tx_check = lr20xx_tx_check,
	.tx_start = lr20xx_send_packet,
	.rx_prepare = lr20xx_rx_prepare,
	.rx_start = lr20xx_set_rx,
	.rx_duty_cycle_start = lr20xx_set_rx_duty_cycle,
	.rx_read = lr20xx_read_packet,
	.cw_start = lr20xx_start_cw,
	.airtime = lr20xx_lora_airtime,
	.rssi = lr20xx_get_rssi_inst,
};

static DEVICE_API(lora, lr20xx_lora_api) = {
	.config = lr20xx_lora_config,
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
static int lr20xx_pm_action(const struct device *dev,
			    enum pm_device_action action)
{
	if (!k_can_yield()) {
		return -ENOTSUP;
	}

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		lr20xx_suspend(dev);
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		return lr20xx_resume(dev);
	default:
		return -ENOTSUP;
	}
}
#endif

static int lr20xx_init(const struct device *dev)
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
	ret = lr20xx_chip_init(dev);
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

#define LR20XX_GET_IRQ_DIO_IMPL(node_id, _prop, idx)						\
	IF_ENABLED(IS_EQ(DT_ENUM_IDX_BY_IDX(node_id, _prop, idx), LR20XX_DIO_FUNCTION_IRQ_PREP),\
		   (idx))

#define LR20XX_GET_IRQ_DIO(node_id)								\
	DT_FOREACH_PROP_ELEM(node_id, dio_functions, LR20XX_GET_IRQ_DIO_IMPL)

#define LR20XX_CHECK_IRQ_DIO_IMPL(node_id, _prop, idx)						\
	+ IS_EQ(DT_ENUM_IDX_BY_IDX(node_id, _prop, idx), LR20XX_DIO_FUNCTION_IRQ_PREP)

#define LR20XX_CHECK_IRQ_DIO(node_id)								\
	0 DT_FOREACH_PROP_ELEM(node_id, dio_functions, LR20XX_CHECK_IRQ_DIO_IMPL)

#define LR20XX_GET_ENUM_DIOS(node_id, _prop)							\
	{											\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 0),						\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 1),						\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 2),						\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 3),						\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 4),						\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 5),						\
		DT_ENUM_IDX_BY_IDX(node_id, _prop, 6),						\
	}

#define LR20XX_INIT(node_id, _variant)								\
	BUILD_ASSERT(LR20XX_CHECK_IRQ_DIO(node_id) == 1, "Must have exactly one IRQ DIO");	\
	BUILD_ASSERT(DT_ENUM_IDX_BY_IDX(node_id, dio_sleep_pulls, 0) ==				\
		LR20XX_DIO_SLEEP_PULL_UP, "DIO5 only supports UP sleep pull");			\
	static struct lr20xx_data lr20xx_data_##node_id;					\
												\
	static const struct lr20xx_config lr20xx_config_##node_id = {				\
		.common = { .ops = &lr20xx_radio_ops },						\
		.hal.generation = LORA_GEN_4,							\
		.hal.spi = SPI_DT_SPEC_GET(node_id,						\
					   SPI_WORD_SET(8) | SPI_TRANSFER_MSB),			\
		.hal.spi_wake = SPI_DT_SPEC_GET(node_id,					\
			SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_HOLD_ON_CS | SPI_LOCK_ON),	\
		.hal.reset = GPIO_DT_SPEC_GET(node_id, reset_gpios),				\
		.hal.busy = GPIO_DT_SPEC_GET(node_id, busy_gpios),				\
		.hal.irq = GPIO_DT_SPEC_GET(node_id, irq_gpios),				\
		.variant = _variant,								\
		.dio_functions = LR20XX_GET_ENUM_DIOS(node_id, dio_functions),			\
		.dio_sleep_pulls = LR20XX_GET_ENUM_DIOS(node_id, dio_sleep_pulls),		\
		.tcxo_voltage = DT_ENUM_IDX(node_id, tcxo_voltage),				\
		.lf_clk = DT_ENUM_IDX(node_id, lf_clk),						\
		.tcxo_startup_delay_ms = DT_PROP(node_id, tcxo_power_startup_delay_ms),		\
		.rfsw.standby = DT_PROP(node_id, rfsw_standby),					\
		.rfsw.rx_lf = DT_PROP(node_id, rfsw_rx_lf),					\
		.rfsw.tx_lf = DT_PROP(node_id, rfsw_tx_lf),					\
		.rfsw.rx_hf = DT_PROP(node_id, rfsw_rx_hf),					\
		.rfsw.tx_hf = DT_PROP(node_id, rfsw_tx_hf),					\
		.irq_dio = LR20XX_GET_IRQ_DIO(node_id) + LR20XX_DIO_START,			\
		.use_simo = DT_PROP(node_id, use_simo),						\
		.force_ldro = DT_PROP(node_id, force_ldro),					\
		.rx_boosted = DT_PROP(node_id, rx_boosted),					\
		.extended_rx_bandwidth = DT_PROP(node_id, extended_rx_bandwidth),		\
	};											\
												\
	PM_DEVICE_DT_DEFINE(node_id, lr20xx_pm_action);						\
												\
	DEVICE_DT_DEFINE(node_id, lr20xx_init, PM_DEVICE_DT_GET(node_id),			\
			 &lr20xx_data_##node_id, &lr20xx_config_##node_id,			\
			 POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,				\
			 &lr20xx_lora_api);

DT_FOREACH_STATUS_OKAY_VARGS(semtech_lr2021, LR20XX_INIT, LR20XX_LR2021)
DT_FOREACH_STATUS_OKAY_VARGS(semtech_lr2022, LR20XX_INIT, LR20XX_LR2022)
DT_FOREACH_STATUS_OKAY_VARGS(semtech_lr2012, LR20XX_INIT, LR20XX_LR2012)

/* Check the struct translation */
BUILD_ASSERT(offsetof(struct lr20xx_config, common) == 0);
BUILD_ASSERT(offsetof(struct lr20xx_data, common) == 0);
BUILD_ASSERT(offsetof(struct lr20xx_config, hal) ==
	     offsetof(struct lora_lr_hal_config_parent, hal));
BUILD_ASSERT(offsetof(struct lr20xx_data, hal) ==
	     offsetof(struct lora_lr_hal_data_parent, hal));
