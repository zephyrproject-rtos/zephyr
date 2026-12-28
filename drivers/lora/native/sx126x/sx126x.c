/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/byteorder.h>

#include "sx126x.h"
#include "sx126x_gfsk.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(sx126x, CONFIG_LORA_LOG_LEVEL);

#define SX126X_SF56_MIN_PREAMBLE_LEN	12

#ifdef CONFIG_LORA_GFSK
#define SX126X_IS_GFSK(data) ((data)->gfsk)
#else
#define SX126X_IS_GFSK(data) false
#endif

/* Whether the driver, and not the radio, finds where the packets end */
#define SX126X_GFSK_OWN_LEN(data)                                                                  \
	(SX126X_IS_GFSK(data) && (data)->gfsk_config.packet_len_cb != NULL)

static int bandwidth_to_reg(enum lora_signal_bandwidth bw, uint8_t *reg)
{
	switch (bw) {
	case BW_7_KHZ:
		*reg = SX126X_LORA_BW_7_8;
		return 0;
	case BW_10_KHZ:
		*reg = SX126X_LORA_BW_10_4;
		return 0;
	case BW_15_KHZ:
		*reg = SX126X_LORA_BW_15_6;
		return 0;
	case BW_20_KHZ:
		*reg = SX126X_LORA_BW_20_8;
		return 0;
	case BW_31_KHZ:
		*reg = SX126X_LORA_BW_31_25;
		return 0;
	case BW_41_KHZ:
		*reg = SX126X_LORA_BW_41_7;
		return 0;
	case BW_62_KHZ:
		*reg = SX126X_LORA_BW_62_5;
		return 0;
	case BW_125_KHZ:
		*reg = SX126X_LORA_BW_125;
		return 0;
	case BW_250_KHZ:
		*reg = SX126X_LORA_BW_250;
		return 0;
	case BW_500_KHZ:
		*reg = SX126X_LORA_BW_500;
		return 0;
	default:
		return -EINVAL;
	}
}

static int bandwidth_to_hz(enum lora_signal_bandwidth bw, uint32_t *bw_hz)
{
	switch (bw) {
	case BW_7_KHZ:
		*bw_hz = 7810;
		return 0;
	case BW_10_KHZ:
		*bw_hz = 10420;
		return 0;
	case BW_15_KHZ:
		*bw_hz = 15630;
		return 0;
	case BW_20_KHZ:
		*bw_hz = 20830;
		return 0;
	case BW_31_KHZ:
		*bw_hz = 31250;
		return 0;
	case BW_41_KHZ:
		*bw_hz = 41670;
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
	default:
		return -EINVAL;
	}
}

bool sx126x_setting_is(struct sx126x_data *data, enum sx126x_setting setting, const void *val,
		       size_t len)
{
	struct sx126x_setting_value *known = &data->settings[setting];

	if (known->len == len && memcmp(known->val, val, len) == 0) {
		return true;
	}

	/* Before the write: one that fails must not leave the old value behind as known */
	known->len = 0U;

	return false;
}

void sx126x_setting_written(struct sx126x_data *data, enum sx126x_setting setting, const void *val,
			    size_t len)
{
	struct sx126x_setting_value *known = &data->settings[setting];

	__ASSERT_NO_MSG(len <= sizeof(known->val));

	memcpy(known->val, val, len);
	known->len = len;
}

int sx126x_write_setting(const struct device *dev, enum sx126x_setting setting, uint8_t opcode,
			 const uint8_t *buf, size_t len)
{
	struct sx126x_data *data = dev->data;
	int ret;

	if (sx126x_setting_is(data, setting, buf, len)) {
		return 0;
	}

	ret = sx126x_hal_write_cmd(dev, opcode, buf, len);
	if (ret == 0) {
		sx126x_setting_written(data, setting, buf, len);
	}

	return ret;
}

void sx126x_forget_settings(struct sx126x_data *data)
{
	memset(data->settings, 0, sizeof(data->settings));
}

static bool should_enable_ldro(enum lora_datarate sf, enum lora_signal_bandwidth bw,
			       const struct sx126x_hal_config *config)
{
	uint32_t bw_hz;
	int ret;

	if (config->force_ldro) {
		return true;
	}

	ret = bandwidth_to_hz(bw, &bw_hz);
	__ASSERT_NO_MSG(ret == 0);
	/* Symbol time = 2^SF / BW (in seconds) */
	/* 16.38 ms = 16380 us */
	/* 2^SF / BW > 0.01638 => 2^SF * 1000000 / BW > 16380 */
	uint32_t symbol_time_us = ((1 << sf) * 1000000UL) / bw_hz;

	return symbol_time_us > 16380;
}

static int sx126x_validate_config(const struct device *dev, const struct lora_modem_config *config)
{
	uint8_t bw_reg;
	const struct sx126x_hal_config *hal_config = dev->config;

	/* Check modulation parameters for LLCC68 */
	if (DT_HAS_COMPAT_STATUS_OKAY(semtech_llcc68) && hal_config->variant == SX126X_LLCC68) {
		if (config->bandwidth == BW_125_KHZ) {
			if (config->datarate > SF_9) {
				LOG_ERR("Invalid datarate for LLCC68");
				return -EINVAL;
			}
		} else if (config->bandwidth == BW_250_KHZ) {
			if (config->datarate > SF_10) {
				LOG_ERR("Invalid datarate for LLCC68");
				return -EINVAL;
			}
		} else if (config->bandwidth == BW_500_KHZ) {
			if (config->datarate > SF_11) {
				LOG_ERR("Invalid datarate for LLCC68");
				return -EINVAL;
			}
		} else {
			LOG_ERR("Invalid bandwidth for LLCC68");
			return -EINVAL;
		}
	}

	if (bandwidth_to_reg(config->bandwidth, &bw_reg) < 0) {
		LOG_ERR("Unsupported bandwidth: %d kHz", config->bandwidth);
		return -EINVAL;
	}

	return 0;
}

static int sx126x_set_standby(const struct device *dev, uint8_t mode)
{
	const struct sx126x_hal_config *config = dev->config;
	struct sx126x_data *data = dev->data;
	uint32_t busy_ms = 0U;
	int ret;

	/* The radio gives a TCXO that is off the start-up time it is configured with */
	if ((mode == SX126X_STANDBY_XOSC) && (data->chip_mode == SX126X_CHIP_STANDBY_RC) &&
	    config->dio3_tcxo_enable) {
		busy_ms = config->tcxo_startup_delay_ms;
	}

	data->chip_mode = SX126X_CHIP_OTHER;
	ret = sx126x_hal_write_cmd_busy(dev, SX126X_CMD_SET_STANDBY, &mode, 1, busy_ms);
	if (ret == 0) {
		data->chip_mode = (mode == SX126X_STANDBY_XOSC) ? SX126X_CHIP_STANDBY_XOSC
								: SX126X_CHIP_STANDBY_RC;
	}

	return ret;
}

int sx126x_ensure_standby(const struct device *dev, uint8_t mode)
{
	struct sx126x_data *data = dev->data;
	enum sx126x_chip_mode wanted = (mode == SX126X_STANDBY_XOSC) ? SX126X_CHIP_STANDBY_XOSC
								     : SX126X_CHIP_STANDBY_RC;

	if (data->chip_mode == wanted) {
		return 0;
	}

	return sx126x_set_standby(dev, mode);
}

static int sx126x_set_fallback_mode(const struct device *dev, uint8_t mode)
{
	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_RX_TX_FALLBACK_MODE, &mode, 1);
}

static int sx126x_set_regulator_mode(const struct device *dev, uint8_t mode)
{
	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_REGULATOR_MODE, &mode, 1);
}

static int sx126x_set_buffer_base_address(const struct device *dev,
					  uint8_t tx_base, uint8_t rx_base)
{
	uint8_t buf[2] = { tx_base, rx_base };

	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_BUFFER_BASE_ADDRESS, buf, 2);
}

int sx126x_set_packet_type(const struct device *dev, uint8_t type)
{
	const struct sx126x_hal_config *config = dev->config;
	struct sx126x_data *data = dev->data;
	const uint8_t bit_sync = 0U;
	int ret;

	if (sx126x_setting_is(data, SX126X_SETTING_PACKET_TYPE, &type, sizeof(type))) {
		return 0;
	}

	/* Selecting a modem resets the parameters of both */
	sx126x_forget_settings(data);

	ret = sx126x_hal_write_cmd(dev, SX126X_CMD_SET_PACKET_TYPE, &type, 1);
	if (ret < 0) {
		return ret;
	}

	/*
	 * The LoRa modem uses this register, and any other one needs it cleared (RM0461 4.10.7).
	 * Only the STM32WL manual documents it.
	 */
	if (config->variant == SX126X_STM32WL && type != SX126X_PACKET_TYPE_LORA) {
		ret = sx126x_hal_write_regs(dev, SX126X_REG_GFSK_BIT_SYNC, &bit_sync, 1);
		if (ret < 0) {
			return ret;
		}
	}

	sx126x_setting_written(data, SX126X_SETTING_PACKET_TYPE, &type, sizeof(type));

	return 0;
}

/* Let the interrupts of the current configuration through to DIO1 */
static int sx126x_set_irq_mask(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	uint16_t mask = SX126X_IRQ_TX_DONE | SX126X_IRQ_RX_DONE | SX126X_IRQ_RX_TX_TIMEOUT |
			SX126X_IRQ_CRC_ERR;
	uint8_t buf[8] = {0};

	/* One mask for both directions, which saves writing it at each change of direction */
	if (SX126X_GFSK_OWN_LEN(data)) {
		mask |= SX126X_IRQ_SYNC_WORD_VALID;
	}

	sys_put_be16(mask, &buf[0]);
	sys_put_be16(mask, &buf[2]);

	return sx126x_write_setting(dev, SX126X_SETTING_IRQ_MASK, SX126X_CMD_SET_DIO_IRQ_PARAMS,
				    buf, sizeof(buf));
}

int sx126x_clear_irq_status(const struct device *dev, uint16_t mask)
{
	uint8_t buf[2];

	sys_put_be16(mask, buf);
	return sx126x_hal_write_cmd(dev, SX126X_CMD_CLR_IRQ_STATUS, buf, 2);
}

static int sx126x_get_irq_status(const struct device *dev, uint16_t *status)
{
	uint8_t buf[2];
	int ret;

	ret = sx126x_hal_read_cmd(dev, SX126X_CMD_GET_IRQ_STATUS, buf, 2);
	if (ret == 0) {
		*status = ((uint16_t)buf[0] << 8) | buf[1];
	}

	return ret;
}

static int sx126x_set_dio2_as_rf_switch(const struct device *dev, bool enable)
{
	uint8_t val = enable;

	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_DIO2_AS_RF_SWITCH, &val, 1);
}

static int sx126x_set_dio3_as_tcxo_ctrl(const struct device *dev,
					uint8_t voltage, uint32_t timeout_ms)
{
	/* Timeout in units of 15.625 us */
	uint32_t timeout = SX126X_MS_TO_TIMEOUT(timeout_ms);
	uint8_t buf[4];

	buf[0] = voltage;
	sys_put_be24(timeout, &buf[1]);

	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_DIO3_AS_TCXO_CTRL, buf, 4);
}

static int sx126x_calibrate(const struct device *dev, uint8_t mask)
{
	return sx126x_hal_write_cmd(dev, SX126X_CMD_CALIBRATE, &mask, 1);
}

/*
 * The calibration holds for the band, but also only as long as the temperature stays within 20
 * degrees of what it was (RM0461 4.7.3). The driver has no temperature to compare: an application
 * that needs a new calibration gets one by a change of band or modem, or by a LoRa configuration
 * of a radio that sleeps or is not kept awake.
 */
static int sx126x_calibrate_image(const struct device *dev, uint32_t freq)
{
	struct sx126x_data *data = dev->data;
	uint8_t buf[2];
	int ret;

	if (freq > 900000000) {
		buf[0] = 0xE1;
		buf[1] = 0xE9;
	} else if (freq > 850000000) {
		buf[0] = 0xD7;
		buf[1] = 0xDB;
	} else if (freq > 770000000) {
		buf[0] = 0xC1;
		buf[1] = 0xC5;
	} else if (freq > 460000000) {
		buf[0] = 0x75;
		buf[1] = 0x81;
	} else {
		buf[0] = 0x6B;
		buf[1] = 0x6F;
	}

	if (sx126x_setting_is(data, SX126X_SETTING_IMAGE_CAL, buf, sizeof(buf))) {
		return 0;
	}

	/* Calibrations start from this mode */
	ret = sx126x_ensure_standby(dev, SX126X_STANDBY_RC);
	if (ret < 0) {
		return ret;
	}

	data->chip_mode = SX126X_CHIP_OTHER;

	ret = sx126x_write_setting(dev, SX126X_SETTING_IMAGE_CAL, SX126X_CMD_CALIBRATE_IMAGE, buf,
				   sizeof(buf));
	if (ret < 0) {
		return ret;
	}

	/*
	 * Not documented: on an STM32WLE5, a LoRa reception that follows the calibration without
	 * this command sometimes never receives anything, until the radio is put in standby.
	 */
	return sx126x_set_standby(dev, SX126X_STANDBY_RC);
}

static int sx126x_set_rf_frequency(const struct device *dev, uint32_t freq)
{
	uint32_t freq_reg = SX126X_FREQ_TO_REG(freq);
	uint8_t buf[4];

	sys_put_be32(freq_reg, buf);

	return sx126x_write_setting(dev, SX126X_SETTING_FREQUENCY, SX126X_CMD_SET_RF_FREQUENCY, buf,
				    sizeof(buf));
}

static int sx126x_set_modulation_params(const struct device *dev,
					uint8_t sf, uint8_t bw, uint8_t cr,
					bool ldro)
{
	uint8_t buf[4] = { sf, bw, cr, ldro };

	return sx126x_write_setting(dev, SX126X_SETTING_MODULATION,
				    SX126X_CMD_SET_MODULATION_PARAMS, buf, sizeof(buf));
}

/*
 * Workaround — Modulation Quality with 500 kHz LoRa Bandwidth
 * (DS_SX1261-2_V1.2, chapter 15.1)
 *
 * Must be called before each packet transmission. The bit is cleared only
 * for 500 kHz LoRa; every other LoRa bandwidth and every GFSK setup wants
 * it set.
 */
int sx126x_apply_tx_modulation_workaround(const struct device *dev, bool lora_bw_500)
{
	uint8_t reg_val;
	int ret;

	ret = sx126x_hal_read_regs(dev, SX126X_REG_TX_MODULATION, &reg_val, 1);
	if (ret < 0) {
		return ret;
	}

	if (lora_bw_500) {
		reg_val &= ~BIT(2);
	} else {
		reg_val |= BIT(2);
	}

	return sx126x_hal_write_regs(dev, SX126X_REG_TX_MODULATION, &reg_val, 1);
}

static int sx126x_set_packet_params(const struct device *dev,
				    uint16_t preamble_len, uint8_t header_type,
				    uint8_t payload_len, uint8_t crc_mode,
				    uint8_t invert_iq)
{
	uint8_t buf[6];
	uint8_t reg_val;
	int ret;

	sys_put_be16(preamble_len, &buf[0]);
	buf[2] = header_type;
	buf[3] = payload_len;
	buf[4] = crc_mode;
	buf[5] = invert_iq;

	ret = sx126x_hal_write_cmd(dev, SX126X_CMD_SET_PACKET_PARAMS, buf, 6);
	if (ret < 0) {
		return ret;
	}

	/*
	 * Workaround — Optimizing the Inverted IQ Operation
	 * (DS_SX1261-2_V1.2, chapter 15.4)
	 */
	ret = sx126x_hal_read_regs(dev, SX126X_REG_IQ_POLARITY, &reg_val, 1);
	if (ret < 0) {
		return ret;
	}

	if (invert_iq == SX126X_LORA_IQ_INVERTED) {
		reg_val &= ~BIT(2);
	} else {
		reg_val |= BIT(2);
	}

	return sx126x_hal_write_regs(dev, SX126X_REG_IQ_POLARITY, &reg_val, 1);
}

static int sx126x_set_sync_word(const struct device *dev, const struct lora_modem_config *config)
{
	struct sx126x_data *data = dev->data;
	uint16_t sync_word;
	uint8_t buf[2];
	int ret;

	if (config->sync_word) {
		/* Matching behaviour for other LoRa backends */
		sync_word = 0x0404 | ((config->sync_word & 0xF0) << 8) |
			    ((config->sync_word & 0x0F) << 4);
	} else {
		sync_word = config->public_network ? SX126X_LORA_SYNC_WORD_PUBLIC
						   : SX126X_LORA_SYNC_WORD_PRIVATE;
	}

	sys_put_be16(sync_word, buf);
	if (sx126x_setting_is(data, SX126X_SETTING_SYNC_WORD, buf, sizeof(buf))) {
		return 0;
	}

	ret = sx126x_hal_write_regs(dev, SX126X_REG_LORA_SYNC_WORD_MSB, buf, sizeof(buf));
	if (ret == 0) {
		sx126x_setting_written(data, SX126X_SETTING_SYNC_WORD, buf, sizeof(buf));
	}

	return ret;
}

int sx126x_set_rx_gain(const struct device *dev, bool boosted)
{
	uint8_t val = boosted ? SX126X_RX_GAIN_BOOSTED : SX126X_RX_GAIN_POWER_SAVING;
	struct sx126x_data *data = dev->data;
	int ret;

	if (sx126x_setting_is(data, SX126X_SETTING_RX_GAIN, &val, sizeof(val))) {
		return 0;
	}

	ret = sx126x_hal_write_regs(dev, SX126X_REG_RX_GAIN, &val, 1);
	if (ret == 0) {
		sx126x_setting_written(data, SX126X_SETTING_RX_GAIN, &val, sizeof(val));
	}

	return ret;
}

/* Transmit, without limit when timeout_ms is 0 */
int sx126x_set_tx(const struct device *dev, uint32_t timeout_ms)
{
	struct sx126x_data *data = dev->data;
	uint32_t timeout = SX126X_MS_TO_TIMEOUT(timeout_ms);
	uint8_t buf[3];

	data->chip_mode = SX126X_CHIP_OTHER;
	sys_put_be24(timeout, buf);
	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_TX, buf, 3);
}

static int sx126x_set_stop_timer_on_preamble(const struct device *dev,
					    bool enable)
{
	uint8_t val = enable;

	return sx126x_hal_write_cmd(dev, SX126X_CMD_STOP_TIMER_ON_PREAMBLE,
				    &val, 1);
}

/*
 * Read this if you have trouble making the duty cycle working reliably.
 * I have wasted many hours on this so I'm passing this along.
 *
 * The driver sets StopTimerOnPreamble = true before entering duty
 * cycle mode. This makes the radio stay in RX once a preamble is
 * detected, instead of going back to sleep when the RX window
 * expires. The radio then searches for the sync word within a
 * window sized by the receiver's preamble_len. This value must
 * match the sender's: a mismatch causes the demodulator to stop
 * searching before the sync word arrives.
 *
 * Matching preamble_len — OK (works even if RX joins mid-preamble)
 *
 *   TX  |#########< 100 preamble symbols >###########|SW|HDR| payload |
 *                       ^                            ^
 *   RX  ..sleep..|==RX==|<<< stays in RX >>>>>>>>>>>>|
 *                   ^                                |
 *                   preamble detected                |
 *                   timer stops (StopTimerOnPreamble)|
 *                   search window = 100 symbols      |
 *                   sync word found -----------------+
 *                   --> full packet received, RX_DONE
 *
 * Mismatched preamble_len (RX = 8, TX = 100) — FAIL
 *
 *   TX  |#########< 100 preamble symbols >###########|SW|HDR| payload |
 *                       ^                            ^
 *   RX  ..sleep..|==RX==|<<< stays in RX             |
 *                   ^        but gives up here       |
 *                   |        |<-8->|                 |
 *                   preamble detected                |
 *                   search window = only 8 symbols   |
 *                   sync word NOT found within window
 *                   --> demodulator fails, packet lost
 *
 * See samples/drivers/lora/duty_cycle/
 */
static int sx126x_set_rx_duty_cycle(const struct device *dev,
				    uint32_t rx_ms, uint32_t sleep_ms)
{
	struct sx126x_data *data = dev->data;
	uint8_t buf[6];
	int ret;

	/* The driver follows such a packet with a timer, and asleep the radio has no answer */
	if (SX126X_GFSK_OWN_LEN(data)) {
		LOG_ERR("No duty cycle with a packet length callback");
		return -ENOTSUP;
	}

	sys_put_be24(SX126X_MS_TO_TIMEOUT(rx_ms), &buf[0]);
	sys_put_be24(SX126X_MS_TO_TIMEOUT(sleep_ms), &buf[3]);

	/* The cycle starts from this mode, and a packet leaves the radio in the fallback mode */
	ret = sx126x_ensure_standby(dev, SX126X_STANDBY_RC);
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_set_stop_timer_on_preamble(dev, true);
	if (ret < 0) {
		return ret;
	}

	data->chip_mode = SX126X_CHIP_OTHER;
	/* Not put to sleep by the driver, which still takes it to be awake */
	data->slept = true;

	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_RX_DUTY_CYCLE, buf, 6);
}

int sx126x_set_rx(const struct device *dev, uint32_t timeout_ms)
{
	struct sx126x_data *data = dev->data;
	uint32_t timeout;

	if (timeout_ms == 0) {
		timeout = SX126X_RX_TIMEOUT_CONTINUOUS;
	} else {
		timeout = SX126X_MS_TO_TIMEOUT(timeout_ms);
	}

	uint8_t buf[3];
	int ret;

	/* How long the RSSI takes is known for a start with the crystal or TCXO running */
	ret = sx126x_ensure_standby(dev, SX126X_STANDBY_XOSC);
	if (ret < 0) {
		return ret;
	}

	data->chip_mode = SX126X_CHIP_OTHER;
	sys_put_be24(timeout, buf);
	ret = sx126x_hal_write_cmd(dev, SX126X_CMD_SET_RX, buf, 3);

	data->rx_start_cyc = k_cycle_get_32();
	data->rssi_settled = false;

	return ret;
}

static int sx126x_get_rx_buffer_status(const struct device *dev,
				       uint8_t *payload_len, uint8_t *offset)
{
	uint8_t buf[2];
	int ret;

	ret = sx126x_hal_read_cmd(dev, SX126X_CMD_GET_RX_BUFFER_STATUS, buf, 2);
	if (ret == 0) {
		*payload_len = buf[0];
		*offset = buf[1];
	}

	return ret;
}

static int sx126x_get_packet_status(const struct device *dev,
				    int16_t *rssi, int8_t *snr)
{
	struct sx126x_data *data = dev->data;
	uint8_t buf[3];
	int ret;

	/*
	 * The three status bytes carry different readings depending on the
	 * packet type: RxStatus, RssiSync and RssiAvg under GFSK against
	 * RssiPkt, SnrPkt and SignalRssiPkt under LoRa (DS.SX1261-2.W.APP
	 * Rev 2.2, GetPacketStatus).
	 */
	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		ret = sx126x_hal_read_cmd(dev, SX126X_CMD_GET_PACKET_STATUS, buf, 3);
		if (ret == 0) {
			/* RSSI is -value/2 dBm, averaged over the payload */
			*rssi = -((int16_t)buf[2] >> 1);
			/* GFSK estimates no signal-to-noise ratio */
			*snr = 0;
		}

		return ret;
	}

	ret = sx126x_hal_read_cmd(dev, SX126X_CMD_GET_PACKET_STATUS, buf, 2);
	if (ret == 0) {
		/* RSSI is -value/2 dBm */
		*rssi = -((int16_t)buf[0] >> 1);
		/* SNR is value/4 dB (signed) */
		*snr = ((int8_t)buf[1]) >> 2;
	}

	return ret;
}

/*
 * Add a register to the chip's internal retention list so its value
 * survives warm-start sleep cycles (STDBY_RC -> SLEEP -> STDBY_RC).
 */
static int sx126x_add_reg_to_retention(const struct device *dev, uint16_t addr)
{
	uint8_t buf[9];
	uint8_t n;
	int ret;

	ret = sx126x_hal_read_regs(dev, SX126X_REG_RETENTION_LIST, buf, sizeof(buf));
	if (ret < 0) {
		return ret;
	}

	n = buf[0];

	for (uint8_t i = 0; i < n; i++) {
		if (sys_get_be16(&buf[1 + 2 * i]) == addr) {
			return 0;
		}
	}

	if (n >= SX126X_MAX_RETENTION_REGS) {
		LOG_ERR("Retention list full");
		return -ENOSPC;
	}

	buf[0] = n + 1;
	sys_put_be16(addr, &buf[1 + 2 * n]);

	return sx126x_hal_write_regs(dev, SX126X_REG_RETENTION_LIST, buf, sizeof(buf));
}

static int sx126x_clear_device_errors(const struct device *dev)
{
	const uint8_t buf[2] = {0};

	return sx126x_hal_write_cmd(dev, SX126X_CMD_CLR_DEVICE_ERRORS, buf, sizeof(buf));
}

/* Whether the crystal or TCXO has failed to start: 1 if so, 0 if not */
static int sx126x_xosc_failed(const struct device *dev)
{
	uint8_t buf[2];
	int ret;

	ret = sx126x_hal_read_cmd(dev, SX126X_CMD_GET_DEVICE_ERRORS, buf, sizeof(buf));
	if (ret < 0) {
		return ret;
	}

	return (sys_get_be16(buf) & SX126X_DEVICE_ERROR_XOSC_START) != 0U;
}

static int sx126x_chip_init(const struct device *dev)
{
	const struct sx126x_hal_config *config = dev->config;
	const uint8_t symb_num = 0U;
	struct sx126x_data *data = dev->data;
	int ret;

	sx126x_forget_settings(data);

	/* Hardware reset */
	ret = sx126x_hal_reset(dev);
	if (ret < 0) {
		LOG_ERR("Reset failed: %d", ret);
		return ret;
	}

	/* Set standby mode */
	ret = sx126x_set_standby(dev, SX126X_STANDBY_RC);
	if (ret < 0) {
		LOG_ERR("Set standby failed: %d", ret);
		return ret;
	}

	/* Configure TCXO if enabled */
	if (config->dio3_tcxo_enable) {
		ret = sx126x_set_dio3_as_tcxo_ctrl(dev, config->dio3_tcxo_voltage,
						   config->tcxo_startup_delay_ms);
		if (ret < 0) {
			LOG_ERR("Set TCXO failed: %d", ret);
			return ret;
		}

		/* A TCXO leaves XOSC_START_ERR latched after reset. */
		ret = sx126x_clear_device_errors(dev);
		if (ret < 0) {
			LOG_ERR("Clear device errors failed: %d", ret);
			return ret;
		}

		/* Run full calibration after TCXO setup */
		ret = sx126x_calibrate(dev, SX126X_CALIBRATE_ALL);
		if (ret < 0) {
			LOG_ERR("Calibration failed: %d", ret);
			return ret;
		}
	}

	ret = sx126x_xosc_failed(dev);
	if (ret < 0) {
		LOG_ERR("Get device errors failed: %d", ret);
		return ret;
	}

	if (ret > 0 && config->dio3_tcxo_enable) {
		/* Cleared before the calibration, which needs the TCXO: the radio stays silent */
		LOG_ERR("TCXO does not start: check its voltage and start-up time");
		return -EIO;
	}

	if (ret > 0) {
		/* From the reset, when a clock supplied from outside may not have run yet */
		LOG_WRN("Oscillator did not start at reset");
		ret = sx126x_clear_device_errors(dev);
		if (ret < 0) {
			LOG_ERR("Clear device errors failed: %d", ret);
			return ret;
		}
	}

	/* Configure DIO2 as RF switch if enabled */
	if (config->dio2_tx_enable) {
		ret = sx126x_set_dio2_as_rf_switch(dev, true);
		if (ret < 0) {
			LOG_ERR("Set DIO2 RF switch failed: %d", ret);
			return ret;
		}
	}

	/* Set regulator mode */
	ret = sx126x_set_regulator_mode(dev, config->regulator_ldo ?
					SX126X_REGULATOR_LDO : SX126X_REGULATOR_DCDC);
	if (ret < 0) {
		LOG_ERR("Set regulator failed: %d", ret);
		return ret;
	}

	/* Set buffer base addresses */
	ret = sx126x_set_buffer_base_address(dev, 0x00, 0x00);
	if (ret < 0) {
		LOG_ERR("Set buffer base failed: %d", ret);
		return ret;
	}

	/* Set packet type to LoRa */
	ret = sx126x_set_packet_type(dev, SX126X_PACKET_TYPE_LORA);
	if (ret < 0) {
		LOG_ERR("Set packet type failed: %d", ret);
		return ret;
	}

	/*
	 * Keep the crystal or TCXO running after a transmission, so that the next operation does
	 * not wait for it to start. Unless kept awake, the radio is put to sleep or on its RC
	 * oscillator right after.
	 */
	ret = sx126x_set_fallback_mode(dev, SX126X_FALLBACK_STANDBY_XOSC);
	if (ret < 0) {
		LOG_ERR("Set fallback mode failed: %d", ret);
		return ret;
	}

	/* Configure IRQs on DIO1 */
	ret = sx126x_set_irq_mask(dev);
	if (ret < 0) {
		LOG_ERR("Set IRQ params failed: %d", ret);
		return ret;
	}

	/* Clear any pending IRQs */
	ret = sx126x_clear_irq_status(dev, SX126X_IRQ_ALL);
	if (ret < 0) {
		LOG_ERR("Clear IRQ failed: %d", ret);
		return ret;
	}

	/*
	 * No limit on the symbols a LoRa reception waits for. That is the default, but on an
	 * STM32WLE5 every LoRa reception timed out at once until this command was sent after the
	 * reset. Changes of modem and warm-start sleep keep it.
	 */
	ret = sx126x_hal_write_cmd(dev, SX126X_CMD_SET_LORA_SYMB_NUM_TIMEOUT, &symb_num, 1);
	if (ret < 0) {
		LOG_ERR("Set symbol timeout failed: %d", ret);
		return ret;
	}

	/*
	 * Preserve the registers written directly across warm-start sleep
	 * cycles by adding them to the chip's retention list.
	 */
	ret = sx126x_add_reg_to_retention(dev, SX126X_REG_RX_GAIN);
	if (ret < 0) {
		LOG_ERR("Add RX_GAIN to retention failed: %d", ret);
		return ret;
	}

	ret = sx126x_add_reg_to_retention(dev, SX126X_REG_TX_MODULATION);
	if (ret < 0) {
		LOG_ERR("Add TX_MODULATION to retention failed: %d", ret);
		return ret;
	}

	ret = sx126x_add_reg_to_retention(dev, SX126X_REG_TX_CLAMP_CFG);
	if (ret < 0) {
		LOG_ERR("Add TX_CLAMP_CFG to retention failed: %d", ret);
		return ret;
	}

	ret = sx126x_add_reg_to_retention(dev, SX126X_REG_OCP);
	if (ret < 0) {
		LOG_ERR("Add OCP to retention failed: %d", ret);
		return ret;
	}

	LOG_INF("SX126x initialized");
	return 0;
}

void sx126x_set_rf_path(const struct device *dev, bool enable, bool tx)
{
	sx126x_hal_set_antenna_enable(dev, enable);
	/* GPIOs may control external amplifiers even when DIO2 controls the RF switch. */
	sx126x_hal_set_rf_switch(dev, enable, tx);
}

#ifdef CONFIG_PM_DEVICE
static void sx126x_disconnect_gpio(const struct gpio_dt_spec *gpio)
{
	if (gpio->port != NULL) {
		gpio_pin_configure(gpio->port, gpio->pin, GPIO_DISCONNECTED);
	}
}

static void sx126x_disconnect_rf_gpios(const struct device *dev)
{
	const struct sx126x_hal_config *config = dev->config;

	sx126x_disconnect_gpio(&config->antenna_enable);
	sx126x_disconnect_gpio(&config->tx_enable);
	sx126x_disconnect_gpio(&config->rx_enable);
}

static int sx126x_reconnect_rf_gpios(const struct device *dev)
{
	const struct sx126x_hal_config *config = dev->config;
	int ret;

	ret = sx126x_hal_configure_gpio(&config->antenna_enable,
					GPIO_OUTPUT_INACTIVE, "antenna enable");
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_hal_configure_gpio(&config->tx_enable,
					GPIO_OUTPUT_INACTIVE, "TX enable");
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_hal_configure_gpio(&config->rx_enable,
					GPIO_OUTPUT_INACTIVE, "RX enable");
	if (ret < 0) {
		return ret;
	}

	return 0;
}
#endif /* CONFIG_PM_DEVICE */

static int sx126x_sleep(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	uint8_t cfg = SX126X_SLEEP_WARM_START;
	int ret;

	sx126x_set_rf_path(dev, false, false);

	/* BUSY is high in sleep mode: a command would wait for it in vain */
	if (!data->awake) {
		return 0;
	}

	if (!IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_SLEEP)) {
		/* The crystal or TCXO off, which the fallback mode leaves running */
		ret = sx126x_ensure_standby(dev, SX126X_STANDBY_RC);
		if (ret < 0) {
			sx126x_forget_settings(data);
			data->awake = false;
		}

		return ret;
	}

	/* It takes the command in standby only: a stop that failed has left it in an operation */
	if (data->chip_mode == SX126X_CHIP_OTHER) {
		(void)sx126x_set_standby(dev, SX126X_STANDBY_RC);
	}

	/* Disable DIO1 interrupt during sleep */
	sx126x_hal_set_dio1_callback(dev, NULL);

	/* If this fails too: waking a radio that is awake does no harm */
	data->awake = false;
	data->chip_mode = SX126X_CHIP_OTHER;

	ret = sx126x_hal_write_cmd(dev, SX126X_CMD_SET_SLEEP, &cfg, 1);
	if (ret < 0) {
		sx126x_forget_settings(data);
	}

	return ret;
}

/* Between operations kept awake: the crystal or TCXO running. A radio left asleep stays asleep. */
static int sx126x_standby(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	int ret;

	if (!data->awake) {
		return sx126x_sleep(dev);
	}

	sx126x_set_rf_path(dev, false, false);

	ret = sx126x_ensure_standby(dev, SX126X_STANDBY_XOSC);
	if (ret < 0) {
		/* Wake it from scratch for the next operation */
		sx126x_forget_settings(data);
		data->awake = false;
	}

	return ret;
}

/* Set again what the chip lost while it was asleep */
static int sx126x_restore_after_sleep(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_GFSK)) {
		sx126x_gfsk_sleep(dev);
	}

	/* The base addresses are not retained in sleep mode (RM0461 4.6) */
	ret = sx126x_set_buffer_base_address(dev, 0x00, 0x00);
	data->slept = (ret < 0);

	return ret;
}

/* Wake the chip up and get it ready for commands */
static int sx126x_wake_chip(const struct device *dev)
{
	const struct sx126x_hal_config *config = dev->config;
	struct sx126x_data *data = dev->data;
	int ret;

	/*
	 * Wake the chip from sleep by sending GET_STATUS. The NSS edge
	 * wakes the chip which then initializes into STDBY_RC (warm start
	 * retains configuration). Cannot use sx126x_set_standby() here
	 * because the HAL waits for BUSY LOW before sending the SPI command,
	 * but BUSY stays HIGH until the chip is woken by an NSS edge.
	 */
	ret = sx126x_hal_wakeup(dev);
	if (ret < 0) {
		return ret;
	}

	data->chip_mode = SX126X_CHIP_STANDBY_RC;

	ret = sx126x_restore_after_sleep(dev);
	if (ret < 0) {
		return ret;
	}

	/* Clear TCXO startup errors before starting a new radio operation. */
	if (config->dio3_tcxo_enable) {
		ret = sx126x_clear_device_errors(dev);
		if (ret < 0) {
			return ret;
		}
	}

	return data->common.keep_awake ? sx126x_set_standby(dev, SX126X_STANDBY_XOSC) : 0;
}

static int sx126x_wake(const struct device *dev, enum lora_radio_op op)
{
	struct sx126x_data *data = dev->data;
	int ret;

	if (data->awake) {
		/* Left off by the interrupt that ended the operation before this one */
		sx126x_hal_dio1_irq_enable(dev);

		return data->slept ? sx126x_restore_after_sleep(dev) : 0;
	}

	/* Re-enable DIO1 interrupt */
	ret = sx126x_hal_set_dio1_callback(dev, lora_radio_irq);
	if (ret < 0) {
		return ret;
	}

	/* Set first: when waking it fails half way, there is a radio to put to sleep again */
	data->awake = true;
	data->slept = true;
	data->cal_due = (op == LORA_RADIO_OP_CONFIG);
	ret = sx126x_wake_chip(dev);
	if (ret < 0) {
		sx126x_forget_settings(data);
	}

	return ret;
}

/* Take the radio out of the operation it is busy with */
static int sx126x_stop(const struct device *dev, enum lora_radio_op op)
{
	struct sx126x_data *data = dev->data;
	int ret = 0;

	if (IS_ENABLED(CONFIG_LORA_GFSK)) {
		sx126x_gfsk_stop(dev);
	}

	/*
	 * During duty cycle the BUSY pin stays asserted even in the
	 * sleep phase. Wake the radio via a raw NSS edge (bypasses
	 * BUSY check) so the standby command can go through
	 * immediately.
	 */
	if (op == LORA_RADIO_OP_RX_DUTY_CYCLE && sx126x_hal_is_busy(dev)) {
		sx126x_hal_wakeup(dev);
	}

	/*
	 * A radio kept awake does not pass through the other mode: it stops the TCXO, and the next
	 * operation would wait for it to start again. A packet the driver ended has the radio in
	 * standby already.
	 */
	if (data->chip_mode == SX126X_CHIP_OTHER) {
		ret = sx126x_set_standby(dev, data->common.keep_awake ? SX126X_STANDBY_XOSC
								      : SX126X_STANDBY_RC);
	}

	if (IS_ENABLED(CONFIG_LORA_GFSK) && ret == 0) {
		ret = sx126x_gfsk_clean_up(dev);
	}

	if (ret < 0) {
		sx126x_forget_settings(data);
		return ret;
	}

	if (op != LORA_RADIO_OP_CW || !data->common.configured) {
		return 0;
	}

	/* The continuous wave replaced the configured frequency and power */
	if (SX126X_IS_GFSK(data)) {
		return sx126x_config_carrier(dev, data->gfsk_config.frequency,
					     data->gfsk_config.tx_power);
	}

	return sx126x_config_carrier(dev, data->config.frequency, data->config.tx_power);
}

/* Read the packet behind an RX done interrupt. Returns its length. */
static int sx126x_read_packet(const struct device *dev, uint32_t irq_status,
			      uint8_t *buf, uint8_t size, int16_t *rssi, int8_t *snr)
{
	struct sx126x_data *data = dev->data;
	uint8_t payload_len = 0, offset = 0;
	uint8_t len;
	int ret;

	if (SX126X_GFSK_OWN_LEN(data)) {
		return sx126x_gfsk_rx_read(dev, buf, size, rssi, snr);
	}

	ret = sx126x_get_rx_buffer_status(dev, &payload_len, &offset);
	if (ret < 0) {
		LOG_ERR("Failed to get RX buffer status");
		return ret;
	}

	sx126x_get_packet_status(dev, rssi, snr);

	if ((irq_status & SX126X_IRQ_CRC_ERR) != 0) {
		LOG_WRN("CRC error");
		return -EIO;
	}

	len = MIN(payload_len, size);
	ret = sx126x_hal_read_buffer(dev, offset, buf, len);
	if (ret < 0) {
		LOG_ERR("Failed to read RX buffer");
		return ret;
	}

	LOG_DBG("RX done: %d bytes, RSSI=%d, SNR=%d", len, *rssi, *snr);

	return len;
}

/* Read and clear the pending interrupts */
static int sx126x_get_and_clear_irq(const struct device *dev, uint32_t *irq)
{
	struct sx126x_data *data = dev->data;
	uint16_t irq_status = 0;
	int ret;

	ret = sx126x_get_irq_status(dev, &irq_status);
	if (ret < 0) {
		goto failed;
	}

	LOG_DBG("IRQ status: 0x%04x", irq_status);

	/* Clear handled IRQs, and only those: another one may have been raised since */
	if (irq_status != 0U) {
		ret = sx126x_clear_irq_status(dev, irq_status);
		if (ret < 0) {
			goto failed;
		}
	}

	/* The fallback mode */
	if ((irq_status & SX126X_IRQ_TX_DONE) != 0U && data->chip_mode == SX126X_CHIP_OTHER) {
		data->chip_mode = SX126X_CHIP_STANDBY_XOSC;
	}

	*irq = irq_status;

	ret = SX126X_GFSK_OWN_LEN(data) ? sx126x_gfsk_service(dev, irq) : 0;
	if (ret >= 0 || ret == -ECANCELED) {
		return ret;
	}

failed:
	sx126x_forget_settings(data);

	return ret;
}

static int sx126x_set_configured_packet_params(const struct device *dev, uint8_t payload_len,
					       bool rx)
{
	struct sx126x_data *data = dev->data;

	if (SX126X_IS_GFSK(data)) {
		return sx126x_set_gfsk_packet_params(dev, &data->gfsk_config, payload_len, rx);
	}

	/* An implicit length is adjusted for a reception, and must match for a transmission */
	if (data->config.explicit_header_disable && !rx &&
	    payload_len != data->config.implicit_packet_length) {
		return -EINVAL;
	}

	return sx126x_set_packet_params(dev,
				data->config.preamble_len,
				data->config.explicit_header_disable ?
				SX126X_LORA_HEADER_IMPLICIT : SX126X_LORA_HEADER_EXPLICIT,
				data->config.explicit_header_disable ?
				data->config.implicit_packet_length : payload_len,
				data->config.packet_crc_disable ?
				SX126X_LORA_CRC_OFF : SX126X_LORA_CRC_ON,
				data->config.iq_inverted ?
				SX126X_LORA_IQ_INVERTED :
				SX126X_LORA_IQ_STANDARD);
}

static int sx126x_set_tx_power(const struct device *dev, int8_t tx_power, uint32_t frequency)
{
	struct sx126x_data *data = dev->data;
	/* The power amplifier settings of the SX1261 also depend on the side of 400 MHz */
	const uint8_t val[2] = { (uint8_t)tx_power, frequency >= SX126X_FREQ_400MHZ };
	int ret;

	if (sx126x_setting_is(data, SX126X_SETTING_POWER, val, sizeof(val))) {
		return 0;
	}

	ret = sx126x_hal_configure_tx_params(dev, tx_power, frequency, SX126X_RAMP_200_US);
	if (ret == 0) {
		sx126x_setting_written(data, SX126X_SETTING_POWER, val, sizeof(val));
	}

	return ret;
}

/* Frequency and transmit power are reached the same way whichever modem the
 * rest of the configuration is for.
 */
int sx126x_config_carrier(const struct device *dev, uint32_t frequency, int8_t tx_power)
{
	int ret;

	ret = sx126x_calibrate_image(dev, frequency);
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_set_rf_frequency(dev, frequency);
	if (ret < 0) {
		return ret;
	}

	return sx126x_set_tx_power(dev, tx_power, frequency);
}

static int sx126x_apply_lora_config(const struct device *dev, const void *cfg)
{
	const struct lora_modem_config *config = cfg;
	struct sx126x_data *data = dev->data;
	const struct sx126x_hal_config *hal_config = dev->config;
	uint8_t bw_reg;
	bool ldro;
	int ret;

	/* Store configuration */
	memcpy(&data->config, config, sizeof(*config));

	/*
	 * SX126x requires a minimum preamble length of 12 symbols for SF5
	 * and SF6 (DS.SX1261-2.W.APP, Rev 2.2, section 6.1.1).
	 */
	if ((config->datarate == SF_5 || config->datarate == SF_6) &&
	    data->config.preamble_len < SX126X_SF56_MIN_PREAMBLE_LEN) {
		LOG_WRN("SF%d requires minimum %d preamble symbols, clamping from %d",
			config->datarate, SX126X_SF56_MIN_PREAMBLE_LEN,
			data->config.preamble_len);
		data->config.preamble_len = SX126X_SF56_MIN_PREAMBLE_LEN;
	}

	/*
	 * Selecting the modem resets part of the radio, so it comes before
	 * everything the configuration then sets (DS.SX1261-2.W.APP Rev 2.2,
	 * 13.4.2). Like the settings below, it is only written when it changes.
	 */
	ret = sx126x_set_packet_type(dev, SX126X_PACKET_TYPE_LORA);
	if (ret < 0) {
		return ret;
	}

	/*
	 * Each configuration calibrates again, which follows the temperature. Not once the radio
	 * is awake and kept so: a dialog that configures each direction would then start to
	 * receive later than a short preamble lasts.
	 */
	if (data->cal_due || !data->common.keep_awake) {
		data->settings[SX126X_SETTING_IMAGE_CAL].len = 0U;
		data->cal_due = false;
	}

	ret = sx126x_config_carrier(dev, config->frequency, config->tx_power);
	if (ret < 0) {
		return ret;
	}

	/* Set modulation parameters */
	ret = bandwidth_to_reg(config->bandwidth, &bw_reg);
	__ASSERT_NO_MSG(ret == 0);
	ldro = should_enable_ldro(config->datarate, config->bandwidth, hal_config);
	ret = sx126x_set_modulation_params(dev, config->datarate, bw_reg, config->coding_rate,
					   ldro);
	if (ret < 0) {
		return ret;
	}

	/* Set sync word */
	ret = sx126x_set_sync_word(dev, config);
	if (ret < 0) {
		return ret;
	}

	/* Set RX gain */
	ret = sx126x_set_rx_gain(dev, hal_config->rx_boosted);
	if (ret < 0) {
		return ret;
	}

	data->gfsk = false;
	LOG_DBG("Config: freq=%u, SF=%d, BW=%d, CR=%d, power=%d",
		config->frequency, config->datarate, config->bandwidth,
		config->coding_rate, config->tx_power);

	return ret;
}

static int sx126x_lora_config(const struct device *dev, const struct lora_modem_config *config)
{
	int ret;

	ret = sx126x_validate_config(dev, config);
	if (ret < 0) {
		return ret;
	}

	return lora_radio_configure(dev, sx126x_apply_lora_config, config);
}

/* Whether the radio can send data_len bytes as it is configured */
static int sx126x_tx_check(const struct device *dev, uint32_t data_len)
{
	struct sx126x_data *data = dev->data;

	/* The radio clocks out the configured length, so a shorter payload
	 * would put whatever the buffer still held on air.
	 */
	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk && data->gfsk_config.fixed_len &&
	    data_len != data->gfsk_config.payload_len) {
		LOG_ERR("Fixed-length GFSK takes %u bytes, got %u", data->gfsk_config.payload_len,
			data_len);
		return -EINVAL;
	}

	if (SX126X_GFSK_OWN_LEN(data) && data_len == 0U) {
		LOG_ERR("Empty packet");
		return -EINVAL;
	}

	return 0;
}

static int sx126x_send_packet(const struct device *dev, const uint8_t *data_buf,
			      uint32_t data_len)
{
	struct sx126x_data *data = dev->data;
	int ret;

	ret = sx126x_set_irq_mask(dev);
	if (ret < 0) {
		return ret;
	}

	if (SX126X_GFSK_OWN_LEN(data)) {
		return sx126x_gfsk_tx_start(dev, data_buf, data_len);
	}

	/* Set packet parameters */
	ret = sx126x_set_configured_packet_params(dev, data_len, false);
	if (ret < 0) {
		return ret;
	}

	/* Write payload to buffer */
	ret = sx126x_hal_write_buffer(dev, 0x00, data_buf, data_len);
	if (ret < 0) {
		return ret;
	}

	ret = sx126x_apply_tx_modulation_workaround(
		dev, !SX126X_IS_GFSK(data) && data->config.bandwidth == BW_500_KHZ);
	if (ret < 0) {
		return ret;
	}

	/* Enable antenna and set TX path */
	sx126x_set_rf_path(dev, true, true);

	/* Start transmission with 10 second timeout */
	return sx126x_set_tx(dev, SX126X_TX_TIMEOUT_MS);
}

/* Set the radio up for the receptions that follow */
static int sx126x_rx_prepare(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	int ret;

	ret = sx126x_set_irq_mask(dev);
	if (ret < 0) {
		return ret;
	}

	/* Else set at each start, see sx126x_gfsk_rx_start() */
	if (!SX126X_GFSK_OWN_LEN(data)) {
		ret = sx126x_set_configured_packet_params(dev, SX126X_MAX_PAYLOAD_LEN, true);
		if (ret < 0) {
			return ret;
		}
	}

	sx126x_set_rf_path(dev, true, false);

	return 0;
}

static int sx126x_rx_start(const struct device *dev, uint32_t timeout_ms)
{
	struct sx126x_data *data = dev->data;

	/*
	 * Without the timeout of the radio, which could end a long packet: the one who waits for
	 * the packet stops the reception
	 */
	if (SX126X_GFSK_OWN_LEN(data)) {
		return sx126x_gfsk_rx_start(dev);
	}

	return sx126x_set_rx(dev, timeout_ms);
}

static uint32_t sx126x_airtime(const struct device *dev, uint32_t data_len)
{
	struct sx126x_data *data = dev->data;
	uint32_t bw_hz;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		/* No length byte when the framing is the caller's */
		return lora_radio_gfsk_airtime_ms(&data->gfsk_config, data_len,
						  SX126X_GFSK_OWN_LEN(data) ? 0U : BITS_PER_BYTE);
	}

	ret = bandwidth_to_hz(data->config.bandwidth, &bw_hz);
	__ASSERT_NO_MSG(ret == 0);

	return lora_radio_lora_airtime_ms(bw_hz, data->config.datarate,
					data->config.coding_rate, data->config.preamble_len,
					should_enable_ldro(data->config.datarate,
							   data->config.bandwidth, dev->config),
					!data->config.explicit_header_disable,
					!data->config.packet_crc_disable, data_len);
}

int sx126x_get_rssi_inst(const struct device *dev, int16_t *rssi)
{
	uint8_t buf[1];
	int ret;

	ret = sx126x_hal_read_cmd(dev, SX126X_CMD_GET_RSSI_INST, buf, 1);
	if (ret == 0) {
		/* RSSI is -value/2 dBm */
		*rssi = -((int16_t)buf[0] >> 1);
	}

	return ret;
}

/*
 * Wait until the radio reports a level after the start of a reception: before that, it reports the
 * lowest one there is. The manuals do not give the time. Measured on an STM32WLE5:
 * - GFSK, with receiver filters of 9.7 kHz to 467 kHz: about 150 us and 11 periods of the
 *   bandwidth of the filter, from before the command. Counted from after it, as here, that leaves
 *   a margin.
 * - LoRa, at 15.6 kHz to 500 kHz: 128 periods of the bandwidth from after the command, whatever
 *   the spreading factor.
 */
static void sx126x_wait_rssi(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	uint32_t bw_hz = 0U;
	uint32_t periods;

	if (data->rssi_settled) {
		return;
	}

	if (SX126X_IS_GFSK(data)) {
		bw_hz = sx126x_gfsk_rx_bandwidth(dev);
		periods = 12U;
	} else {
		(void)bandwidth_to_hz(data->config.bandwidth, &bw_hz);
		periods = 128U;
	}

	__ASSERT_NO_MSG(bw_hz != 0U);
	lora_radio_wait_since(data->rx_start_cyc,
			      150U + DIV_ROUND_UP(periods * USEC_PER_SEC, bw_hz));
	data->rssi_settled = true;
}

static int sx126x_rssi(const struct device *dev, int16_t *rssi)
{
	sx126x_wait_rssi(dev);

	return sx126x_get_rssi_inst(dev, rssi);
}

static int sx126x_start_cw(const struct device *dev, uint32_t frequency, int8_t tx_power)
{
	struct sx126x_data *data = dev->data;
	int ret;

	/* The next configuration is written in full */
	sx126x_forget_settings(data);

	/* Set frequency */
	ret = sx126x_set_rf_frequency(dev, frequency);
	if (ret < 0) {
		return ret;
	}

	/* Set PA config and TX power */
	ret = sx126x_set_tx_power(dev, tx_power, frequency);
	if (ret < 0) {
		return ret;
	}

	/* Enable antenna and TX path */
	sx126x_set_rf_path(dev, true, true);

	/* Start CW transmission */
	data->chip_mode = SX126X_CHIP_OTHER;
	return sx126x_hal_write_cmd(dev, SX126X_CMD_SET_TX_CONTINUOUS_WAVE, NULL, 0);
}

static const struct lora_radio_ops sx126x_radio_ops = {
	.irq_tx_done = SX126X_IRQ_TX_DONE,
	.irq_rx_done = SX126X_IRQ_RX_DONE,
	.irq_timeout = SX126X_IRQ_RX_TX_TIMEOUT,
	.sleeps = IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_SLEEP),
	.wake = sx126x_wake,
	.sleep = sx126x_sleep,
	.standby = sx126x_standby,
	.stop = sx126x_stop,
	.irq_get = sx126x_get_and_clear_irq,
	.irq_rearm = sx126x_hal_dio1_irq_enable,
	.tx_check = sx126x_tx_check,
	.tx_start = sx126x_send_packet,
	.rx_prepare = sx126x_rx_prepare,
	.rx_start = sx126x_rx_start,
	.rx_duty_cycle_start = sx126x_set_rx_duty_cycle,
	.rx_read = sx126x_read_packet,
	.cw_start = sx126x_start_cw,
	.airtime = sx126x_airtime,
	.rssi = sx126x_rssi,
};

static DEVICE_API(lora, sx126x_lora_api) = {
	.config = sx126x_lora_config,
#ifdef CONFIG_LORA_GFSK
	.config_gfsk = sx126x_lora_config_gfsk,
#endif
	.send = lora_radio_send,
	.send_async = lora_radio_send_async,
	.recv = lora_radio_recv,
	.recv_async = lora_radio_recv_async,
	.recv_duty_cycle = lora_radio_recv_duty_cycle,
	.recv_duty_cycle_async = lora_radio_recv_duty_cycle_async,
	.airtime = lora_radio_airtime,
	.test_cw = lora_radio_test_cw,
	.rssi = lora_radio_rssi,
	.keep_awake = lora_radio_keep_awake,
};

#ifdef CONFIG_PM_DEVICE
static int sx126x_pm_action(const struct device *dev,
			    enum pm_device_action action)
{
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		sx126x_disconnect_rf_gpios(dev);
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		return sx126x_reconnect_rf_gpios(dev);
	default:
		return -ENOTSUP;
	}
}
#endif

static int sx126x_init(const struct device *dev)
{
	struct sx126x_data *data = dev->data;
	int ret;

	/* Initialize data structures */
	lora_radio_init(dev);
	if (IS_ENABLED(CONFIG_LORA_GFSK)) {
		sx126x_gfsk_init(dev);
	}

	/* Initialize HAL */
	ret = sx126x_hal_init(dev);
	if (ret < 0) {
		LOG_ERR("HAL init failed: %d", ret);
		return ret;
	}

	/* Setup DIO1 interrupt callback */
	ret = sx126x_hal_set_dio1_callback(dev, lora_radio_irq);
	if (ret < 0) {
		LOG_ERR("DIO1 callback setup failed: %d", ret);
		return ret;
	}

	/* Initialize chip */
	ret = sx126x_chip_init(dev);
	if (ret < 0) {
		LOG_ERR("Chip init failed: %d", ret);
		return ret;
	}

	data->awake = true;

	/*
	 * Place the radio into sleep mode upon boot.
	 * The required lora_config call before transmission or reception
	 * will wake the radio. It is automatically placed back into sleep
	 * mode upon TX or RX completion.
	 */
	if (IS_ENABLED(CONFIG_LORA_SX126X_NATIVE_SLEEP)) {
		ret = sx126x_sleep(dev);
		if (ret < 0) {
			LOG_ERR("Initial sleep failed: %d", ret);
			return ret;
		}
	}

	return 0;
}

/*
 * External SX126x device instantiation
 */
#ifdef CONFIG_LORA_SX126X_NATIVE_STANDALONE

#define SX126X_INIT(node_id, variant_in)							\
	static struct sx126x_data sx126x_data_##node_id;					\
												\
	static const struct sx126x_hal_config sx126x_config_##node_id = {			\
		.common = { .ops = &sx126x_radio_ops },						\
		.spi = SPI_DT_SPEC_GET(node_id, SPI_WORD_SET(8) | SPI_TRANSFER_MSB),		\
		.reset = GPIO_DT_SPEC_GET(node_id, reset_gpios),				\
		.busy = GPIO_DT_SPEC_GET(node_id, busy_gpios),					\
		.dio1 = GPIO_DT_SPEC_GET(node_id, dio1_gpios),					\
		.variant = variant_in,								\
		.antenna_enable = GPIO_DT_SPEC_GET_OR(node_id, antenna_enable_gpios, {0}),	\
		.tx_enable = GPIO_DT_SPEC_GET_OR(node_id, tx_enable_gpios, {0}),		\
		.rx_enable = GPIO_DT_SPEC_GET_OR(node_id, rx_enable_gpios, {0}),		\
		.dio2_tx_enable = DT_PROP(node_id, dio2_tx_enable),				\
		.dio3_tcxo_enable = DT_NODE_HAS_PROP(node_id, dio3_tcxo_voltage),		\
		.dio3_tcxo_voltage = DT_PROP_OR(node_id, dio3_tcxo_voltage, 0),			\
		.tcxo_startup_delay_ms = DT_PROP_OR(node_id, tcxo_power_startup_delay_ms, 10),	\
		.rx_boosted = DT_PROP(node_id, rx_boosted),					\
		.regulator_ldo = DT_PROP(node_id, regulator_ldo),				\
		.force_ldro = DT_PROP(node_id, force_ldro),					\
	};											\
												\
	PM_DEVICE_DT_DEFINE(node_id, sx126x_pm_action);						\
												\
	DEVICE_DT_DEFINE(node_id, sx126x_init, PM_DEVICE_DT_GET(node_id),			\
			 &sx126x_data_##node_id, &sx126x_config_##node_id,			\
			 POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,				\
			 &sx126x_lora_api);

DT_FOREACH_STATUS_OKAY_VARGS(semtech_sx1262, SX126X_INIT, SX126X_SX1262)
DT_FOREACH_STATUS_OKAY_VARGS(semtech_sx1261, SX126X_INIT, SX126X_SX1261)
DT_FOREACH_STATUS_OKAY_VARGS(semtech_sx1268, SX126X_INIT, SX126X_SX1268)
DT_FOREACH_STATUS_OKAY_VARGS(semtech_llcc68, SX126X_INIT, SX126X_LLCC68)

#endif /* CONFIG_LORA_SX126X_NATIVE_STANDALONE */

/*
 * STM32WL Sub-GHz radio device instantiation
 */
#ifdef CONFIG_LORA_SX126X_NATIVE_STM32WL

#define SX126X_STM32WL_PA_OUTPUT(inst)						\
	COND_CODE_1(DT_INST_ENUM_IDX(inst, power_amplifier_output),		\
		    (SX126X_PA_OUTPUT_RFO_HP), (SX126X_PA_OUTPUT_RFO_LP))

#define SX126X_STM32WL_INIT(inst)						\
	static struct sx126x_data sx126x_stm32wl_data_##inst;			\
										\
	static const struct sx126x_hal_config sx126x_stm32wl_config_##inst = {	\
		.common = { .ops = &sx126x_radio_ops },				\
		.spi = SPI_DT_SPEC_INST_GET(inst,				\
					    SPI_WORD_SET(8) | SPI_TRANSFER_MSB), \
		.pa_output = SX126X_STM32WL_PA_OUTPUT(inst),			\
		.rfo_lp_max_power = DT_INST_PROP(inst, rfo_lp_max_power),	\
		.rfo_hp_max_power = DT_INST_PROP(inst, rfo_hp_max_power),	\
		.variant = SX126X_STM32WL,					\
		.antenna_enable = GPIO_DT_SPEC_INST_GET_OR(inst,		\
							   antenna_enable_gpios, \
							   {0}),		\
		.tx_enable = GPIO_DT_SPEC_INST_GET_OR(inst, tx_enable_gpios,	\
						      {0}),			\
		.rx_enable = GPIO_DT_SPEC_INST_GET_OR(inst, rx_enable_gpios,	\
						      {0}),			\
		.dio2_tx_enable = DT_INST_PROP(inst, dio2_tx_enable),		\
		.dio3_tcxo_enable = DT_INST_NODE_HAS_PROP(inst, dio3_tcxo_voltage), \
		.dio3_tcxo_voltage = DT_INST_PROP_OR(inst, dio3_tcxo_voltage, 0), \
		.tcxo_startup_delay_ms = DT_INST_PROP_OR(inst,			\
						tcxo_power_startup_delay_ms, 10), \
		.rx_boosted = DT_INST_PROP(inst, rx_boosted),			\
		.regulator_ldo = DT_INST_PROP(inst, regulator_ldo),		\
		.force_ldro = DT_INST_PROP(inst, force_ldro),			\
	};									\
										\
	PM_DEVICE_DT_INST_DEFINE(inst, sx126x_pm_action);			\
										\
	DEVICE_DT_INST_DEFINE(inst, sx126x_init,				\
			      PM_DEVICE_DT_INST_GET(inst),			\
			      &sx126x_stm32wl_data_##inst,			\
			      &sx126x_stm32wl_config_##inst,			\
			      POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,		\
			      &sx126x_lora_api);

#define DT_DRV_COMPAT st_stm32wl_subghz_radio
DT_INST_FOREACH_STATUS_OKAY(SX126X_STM32WL_INIT)

#undef DT_DRV_COMPAT

#endif /* CONFIG_LORA_SX126X_NATIVE_STM32WL */
