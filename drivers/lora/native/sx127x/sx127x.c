/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Native driver for the Semtech SX1276 and SX1278 transceivers: the LoRa modem, and the FSK
 * modem in packet mode (sx127x_gfsk.c).
 */

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/lora.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "sx127x.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(sx127x, CONFIG_LORA_LOG_LEVEL);

#define SX127X_RESET_PULSE_MS 1
#define SX127X_RESET_WAIT_MS  6

/* Frequency below which the low band settings apply */
#define SX127X_HF_THRESHOLD_HZ 525000000U
/* LoRa bandwidths of 250 kHz and above are not available in band 3 */
#define SX127X_BAND3_MAX_HZ    175000000U
#define SX127X_FREQ_MIN_HZ     137000000U

/* The image is calibrated again when the frequency moves further than this */
#define SX127X_IMAGE_CAL_SPAN_HZ    10000000U
#define SX127X_IMAGE_CAL_POLL_US    100U
#define SX127X_IMAGE_CAL_POLL_COUNT 200U

#define SX127X_LORA_RSSI_OFFSET_HF 157
#define SX127X_LORA_RSSI_OFFSET_LF 164

/* Widest LoRa bandwidth the receiver is tuned off the channel for, errata 2.3 */
#define SX127X_LORA_IF_SHIFT_MAX_HZ 41670U

/* LoRa symbols longer than this need the low data rate optimization */
#define SX127X_LDRO_SYMBOL_US 16000U

/* Start-up time of the crystal oscillator, TS_OSC in the data sheet */
#define SX127X_OSC_STARTUP_US 250U

/* Most transmit power on each output, in dBm */
#define SX127X_RFO_POWER_MIN      (-4)
#define SX127X_RFO_POWER_MAX      15
#define SX127X_BOOST_POWER_MIN    2
#define SX127X_BOOST_POWER_MAX    20
#define SX127X_BOOST_POWER_NO_DAC 17
#define SX127X_PA_AUTO_RFO_MAX    14

static int sx127x_transceive(const struct device *dev, uint8_t addr, bool write, uint8_t *buf,
			     size_t len)
{
	const struct sx127x_config *config = dev->config;
	uint8_t cmd = write ? (addr | BIT(7)) : addr;
	const struct spi_buf bufs[] = {
		{.buf = &cmd, .len = sizeof(cmd)},
		{.buf = buf, .len = len},
	};
	const struct spi_buf_set set = {.buffers = bufs, .count = ARRAY_SIZE(bufs)};

	if (write) {
		return spi_write_dt(&config->spi, &set);
	}

	return spi_transceive_dt(&config->spi, &set, &set);
}

int sx127x_read_regs(const struct device *dev, uint8_t addr, uint8_t *buf, size_t len)
{
	return sx127x_transceive(dev, addr, false, buf, len);
}

int sx127x_write_regs(const struct device *dev, uint8_t addr, const uint8_t *buf, size_t len)
{
	/* The bus only reads from the buffer of a write */
	return sx127x_transceive(dev, addr, true, (uint8_t *)buf, len);
}

int sx127x_read_reg(const struct device *dev, uint8_t addr, uint8_t *val)
{
	return sx127x_read_regs(dev, addr, val, 1U);
}

int sx127x_write_reg(const struct device *dev, uint8_t addr, uint8_t val)
{
	return sx127x_write_regs(dev, addr, &val, 1U);
}

static int sx127x_update_reg(const struct device *dev, uint8_t addr, uint8_t mask, uint8_t val)
{
	uint8_t reg;
	int ret;

	ret = sx127x_read_reg(dev, addr, &reg);
	if (ret < 0) {
		return ret;
	}

	return sx127x_write_reg(dev, addr, (reg & ~mask) | (val & mask));
}

int sx127x_set_mode(const struct device *dev, uint8_t mode)
{
	struct sx127x_data *data = dev->data;

	return sx127x_write_reg(dev, SX127X_REG_OPMODE,
				(data->lora_modem ? SX127X_OPMODE_LONG_RANGE : 0U) |
					SX127X_OPMODE_LF_ON | mode);
}

/* From sleep mode to standby, which starts the oscillator */
static int sx127x_leave_sleep(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	int ret;

	ret = sx127x_set_mode(dev, SX127X_OPMODE_STANDBY);
	data->wake_cyc = k_cycle_get_32();
	/* With control of the TCXO, its start-up time has passed */
	data->woken = !data->tcxo_on;

	return ret;
}

/*
 * The modem can only be changed in sleep mode. The radio goes back to standby if an operation
 * has it awake, else it stays asleep: a configuration only writes registers, which the radio
 * takes in sleep mode too.
 */
static int sx127x_select_modem(const struct device *dev, bool lora)
{
	struct sx127x_data *data = dev->data;
	int ret;

	ret = sx127x_set_mode(dev, SX127X_OPMODE_SLEEP);
	if (ret < 0) {
		return ret;
	}

	data->lora_modem = lora;
	ret = sx127x_set_mode(dev, SX127X_OPMODE_SLEEP);
	if (ret < 0 || !data->awake) {
		return ret;
	}

	return sx127x_leave_sleep(dev);
}

static void sx127x_gpio_set(const struct gpio_dt_spec *spec, bool active)
{
	if (spec->port != NULL) {
		(void)gpio_pin_set_dt(spec, active ? 1 : 0);
	}
}

void sx127x_set_rf_path(const struct device *dev, bool enable, bool tx)
{
	const struct sx127x_config *config = dev->config;
	struct sx127x_data *data = dev->data;

	/* Switch the paths off before another one goes on */
	sx127x_gpio_set(&config->rfi_enable, enable && !tx);
	sx127x_gpio_set(&config->rfo_enable, enable && tx && !data->pa_boost);
	sx127x_gpio_set(&config->pa_boost_enable, enable && tx && data->pa_boost);
	sx127x_gpio_set(&config->antenna_enable, enable);
}

static void sx127x_set_tcxo(const struct device *dev, bool on)
{
	const struct sx127x_config *config = dev->config;
	struct sx127x_data *data = dev->data;

	if (config->tcxo_power.port == NULL || data->tcxo_on == on) {
		return;
	}

	(void)gpio_pin_set_dt(&config->tcxo_power, on ? 1 : 0);
	data->tcxo_on = on;
	if (on && config->tcxo_startup_delay_ms > 0U) {
		k_msleep(config->tcxo_startup_delay_ms);
	}
}

static int sx127x_set_irq(const struct device *dev, bool enable)
{
	const struct sx127x_config *config = dev->config;
	int ret;

	ret = gpio_pin_interrupt_configure_dt(&config->dio0,
					      enable ? GPIO_INT_EDGE_TO_ACTIVE : GPIO_INT_DISABLE);
	if (ret < 0) {
		return ret;
	}

	/* FIFO level on DIO1: both edges, to refill on transmit and drain on receive */
	return gpio_pin_interrupt_configure_dt(&config->dio1,
					       enable ? GPIO_INT_EDGE_BOTH : GPIO_INT_DISABLE);
}

static int sx127x_set_frequency(const struct device *dev, uint32_t freq)
{
	/* Rounded down, as the SX126x driver and the Sub-IoT SX127x driver do */
	uint32_t frf = (uint32_t)(((uint64_t)freq << 19) / SX127X_XTAL_HZ);
	uint8_t buf[3] = {(uint8_t)(frf >> 16), (uint8_t)(frf >> 8), (uint8_t)frf};
	struct sx127x_data *data = dev->data;
	int ret;

	ret = sx127x_write_regs(dev, SX127X_REG_FRF_MSB, buf, sizeof(buf));
	data->carrier_freq = (ret < 0) ? 0U : freq;

	return ret;
}

/*
 * Calibrate the receiver image rejection at the frequency set. The calibration runs in FSK
 * standby, with the power amplifier off. It needs the clock: the TCXO goes on for it, and
 * off again with the radio's next sleep.
 */
static int sx127x_calibrate_image(const struct device *dev, uint32_t freq)
{
	struct sx127x_data *data = dev->data;
	uint8_t pa_config;
	uint8_t val = SX127X_IMAGE_CAL_RUNNING;
	int ret;
	int err;

	sx127x_set_tcxo(dev, true);
	ret = sx127x_set_mode(dev, SX127X_OPMODE_STANDBY);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_read_reg(dev, SX127X_REG_PA_CONFIG, &pa_config);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_write_reg(dev, SX127X_REG_PA_CONFIG, 0U);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_write_reg(dev, SX127X_REG_IMAGE_CAL, SX127X_IMAGE_CAL_START);
	if (ret < 0) {
		return ret;
	}

	for (uint32_t i = 0U; i < SX127X_IMAGE_CAL_POLL_COUNT; i++) {
		ret = sx127x_read_reg(dev, SX127X_REG_IMAGE_CAL, &val);
		if (ret < 0 || (val & SX127X_IMAGE_CAL_RUNNING) == 0U) {
			break;
		}

		k_usleep(SX127X_IMAGE_CAL_POLL_US);
	}

	if (ret == 0 && (val & SX127X_IMAGE_CAL_RUNNING) != 0U) {
		LOG_ERR("Image calibration timeout");
		ret = -ETIMEDOUT;
	}

	if (ret == 0) {
		data->cal_freq = freq;
	}

	/* Restore the power amplifier, also after a failed calibration */
	err = sx127x_write_reg(dev, SX127X_REG_PA_CONFIG, pa_config);

	return (ret < 0) ? ret : err;
}

static int sx127x_set_tx_power(const struct device *dev, int8_t power)
{
	const struct sx127x_config *config = dev->config;
	struct sx127x_data *data = dev->data;
	uint8_t pa_dac = SX127X_PA_DAC_DEFAULT;
	uint8_t ocp = SX127X_OCP_100_MA;
	uint8_t pa_config;
	bool boost;
	int ret;

	if (config->pa_output == SX127X_PA_AUTO) {
		boost = power > SX127X_PA_AUTO_RFO_MAX;
	} else {
		boost = config->pa_output == SX127X_PA_BOOST;
	}

	if (boost) {
		power = CLAMP(power, SX127X_BOOST_POWER_MIN, SX127X_BOOST_POWER_MAX);
		if (power > SX127X_BOOST_POWER_NO_DAC) {
			/* +20 dBm: high power DAC, more current allowed */
			pa_dac = SX127X_PA_DAC_20_DBM;
			ocp = SX127X_OCP_240_MA;
			pa_config = SX127X_PA_CONFIG_PA_BOOST | (uint8_t)(power - 5);
		} else {
			/* Pout = 17 - (15 - OutputPower) */
			pa_config = SX127X_PA_CONFIG_PA_BOOST | (uint8_t)(power - 2);
		}
	} else {
		power = CLAMP(power, SX127X_RFO_POWER_MIN, SX127X_RFO_POWER_MAX);
		if (power > 0) {
			/* Pmax = 15 dBm, Pout = Pmax - (15 - OutputPower) */
			pa_config = SX127X_PA_CONFIG_MAX_POWER(7) | (uint8_t)power;
		} else {
			/* Pmax = 10.8 dBm */
			pa_config = SX127X_PA_CONFIG_MAX_POWER(0) | (uint8_t)(power + 4);
		}
	}

	ret = sx127x_update_reg(dev, SX127X_REG_PA_DAC, SX127X_PA_DAC_MASK, pa_dac);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_write_reg(dev, SX127X_REG_OCP, ocp);
	if (ret < 0) {
		return ret;
	}

	data->pa_boost = boost;

	return sx127x_write_reg(dev, SX127X_REG_PA_CONFIG, pa_config);
}

int sx127x_config_carrier(const struct device *dev, bool lora, uint32_t frequency, int8_t tx_power)
{
	struct sx127x_data *data = dev->data;
	uint32_t diff = (frequency > data->cal_freq) ? frequency - data->cal_freq
						     : data->cal_freq - frequency;
	bool known = data->carrier_valid;
	int ret;

	/* Nothing changes: the radio also stays in the mode it is in */
	if (known && data->lora_modem == lora && data->carrier_freq == frequency &&
	    data->carrier_power == tx_power) {
		return 0;
	}

	data->carrier_valid = false;

	/* The receiver image is calibrated with the FSK modem */
	if (data->cal_freq == 0U || diff > SX127X_IMAGE_CAL_SPAN_HZ) {
		ret = sx127x_select_modem(dev, false);
		if (ret < 0) {
			return ret;
		}

		ret = sx127x_set_frequency(dev, frequency);
		if (ret < 0) {
			return ret;
		}

		ret = sx127x_calibrate_image(dev, frequency);
		if (ret < 0) {
			return ret;
		}

		known = false;
	}

	/* The modem is only changed in sleep mode: the radio is not put to sleep for nothing */
	if (!known || data->lora_modem != lora) {
		ret = sx127x_select_modem(dev, lora);
		if (ret < 0) {
			return ret;
		}
	}

	if (!known || data->carrier_freq != frequency) {
		ret = sx127x_set_frequency(dev, frequency);
		if (ret < 0) {
			return ret;
		}

		/* Highest gain; the LNA boost is for the high band only */
		ret = sx127x_write_reg(
			dev, SX127X_REG_LNA,
			SX127X_LNA_GAIN_G1 |
				((frequency >= SX127X_HF_THRESHOLD_HZ) ? SX127X_LNA_BOOST_HF : 0U));
		if (ret < 0) {
			return ret;
		}
	}

	if (!known || data->carrier_power != tx_power) {
		ret = sx127x_set_tx_power(dev, tx_power);
		if (ret < 0) {
			return ret;
		}
	}

	data->carrier_power = tx_power;
	data->carrier_valid = true;

	return 0;
}

static int sx127x_lora_bandwidth(enum lora_signal_bandwidth bw, uint8_t *reg, uint32_t *bw_hz)
{
	static const struct {
		enum lora_signal_bandwidth bw;
		uint32_t hz;
	} bw_table[] = {
		{BW_7_KHZ, 7810},     {BW_10_KHZ, 10420},   {BW_15_KHZ, 15630},
		{BW_20_KHZ, 20830},   {BW_31_KHZ, 31250},   {BW_41_KHZ, 41670},
		{BW_62_KHZ, 62500},   {BW_125_KHZ, 125000}, {BW_250_KHZ, 250000},
		{BW_500_KHZ, 500000},
	};

	/* The register takes the index in this table */
	for (uint8_t i = 0U; i < ARRAY_SIZE(bw_table); i++) {
		if (bw_table[i].bw == bw) {
			*reg = i;
			*bw_hz = bw_table[i].hz;
			return 0;
		}
	}

	return -EINVAL;
}

static bool sx127x_lora_ldro(const struct device *dev, const struct lora_modem_config *lora)
{
	const struct sx127x_config *config = dev->config;
	uint32_t bw_hz;
	uint8_t reg;

	if (config->force_ldro) {
		return true;
	}

	if (sx127x_lora_bandwidth(lora->bandwidth, &reg, &bw_hz) < 0) {
		return false;
	}

	return (uint32_t)((BIT64(lora->datarate) * USEC_PER_SEC) / bw_hz) > SX127X_LDRO_SYMBOL_US;
}

/* How far above the channel the receiver is tuned, errata 2.3 */
static uint32_t sx127x_lora_rx_offset(const struct lora_modem_config *lora)
{
	uint32_t bw_hz;
	uint8_t reg;

	if (sx127x_lora_bandwidth(lora->bandwidth, &reg, &bw_hz) < 0 ||
	    bw_hz > SX127X_LORA_IF_SHIFT_MAX_HZ) {
		return 0U;
	}

	return bw_hz;
}

int sx127x_check_frequency(const struct device *dev, uint32_t freq)
{
	const struct sx127x_config *config = dev->config;

	if (freq < SX127X_FREQ_MIN_HZ || freq > config->freq_max_hz) {
		LOG_ERR("Frequency out of range: %u Hz", freq);
		return -EINVAL;
	}

	return 0;
}

static int sx127x_lora_validate(const struct device *dev, const struct lora_modem_config *lora)
{
	uint32_t bw_hz;
	uint8_t reg;
	int ret;

	ret = sx127x_check_frequency(dev, lora->frequency);
	if (ret < 0) {
		return ret;
	}

	if (sx127x_lora_bandwidth(lora->bandwidth, &reg, &bw_hz) < 0) {
		LOG_ERR("Unsupported bandwidth: %d", lora->bandwidth);
		return -EINVAL;
	}

	if (bw_hz >= 250000U && lora->frequency < SX127X_BAND3_MAX_HZ) {
		LOG_ERR("Bandwidth not available below %u Hz", SX127X_BAND3_MAX_HZ);
		return -EINVAL;
	}

	if (lora->datarate < SF_6 || lora->datarate > SF_12) {
		LOG_ERR("Unsupported spreading factor: %d", lora->datarate);
		return -EINVAL;
	}

	if (lora->datarate == SF_6 && !lora->explicit_header_disable) {
		LOG_ERR("SF6 needs the implicit header mode");
		return -EINVAL;
	}

	if (lora->coding_rate < CR_4_5 || lora->coding_rate > CR_4_8) {
		LOG_ERR("Unsupported coding rate: %d", lora->coding_rate);
		return -EINVAL;
	}

	if (lora->cad.mode != LORA_CAD_MODE_NONE) {
		LOG_ERR("Channel activity detection not supported");
		return -ENOTSUP;
	}

	return 0;
}

/* Whether both configurations give the same LoRa registers: the carrier is set on its own */
static bool sx127x_lora_same_regs(const struct lora_modem_config *a,
				  const struct lora_modem_config *b)
{
	struct lora_modem_config other = *a;

	other.tx = b->tx;
	other.tx_power = b->tx_power;

	return memcmp(&other, b, sizeof(other)) == 0;
}

static int sx127x_lora_apply(const struct device *dev, const void *cfg)
{
	const struct lora_modem_config *lora = cfg;
	struct sx127x_data *data = dev->data;
	bool sf6 = lora->datarate == SF_6;
	bool inverted = lora->iq_inverted;
	uint8_t sync_word;
	uint32_t bw_hz;
	uint8_t bw;
	bool known = data->lora_regs_valid && sx127x_lora_same_regs(&data->config, lora);
	int ret;

	/* Written again in full if this fails half way */
	data->lora_regs_valid = false;
	data->config = *lora;
	data->gfsk = false;
	/* The LoRa modem has other registers at the same addresses */
	data->gfsk_regs_valid = false;

	ret = sx127x_lora_bandwidth(lora->bandwidth, &bw, &bw_hz);
	if (ret < 0) {
		return ret;
	}

	if (lora->sync_word != 0U) {
		sync_word = lora->sync_word;
	} else {
		sync_word = lora->public_network ? SX127X_LR_SYNC_WORD_PUBLIC
						 : SX127X_LR_SYNC_WORD_PRIVATE;
	}

	ret = sx127x_config_carrier(dev, true, lora->frequency, lora->tx_power);
	if (ret < 0) {
		return ret;
	}

	if (known) {
		/* The one register that a transmission changes */
		ret = sx127x_write_reg(dev, SX127X_REG_LR_PAYLOAD_LENGTH,
				       lora->explicit_header_disable ? lora->implicit_packet_length
								     : UINT8_MAX);
		data->lora_regs_valid = (ret == 0);

		return ret;
	}

	const uint8_t regs[][2] = {
		{SX127X_REG_LR_MODEM_CONFIG_1,
		 SX127X_LR_MODEM_CONFIG_1(bw, lora->coding_rate, lora->explicit_header_disable)},
		{SX127X_REG_LR_MODEM_CONFIG_2,
		 SX127X_LR_MODEM_CONFIG_2(lora->datarate, !lora->packet_crc_disable)},
		{SX127X_REG_LR_SYMB_TIMEOUT_LSB, UINT8_MAX},
		{SX127X_REG_LR_MODEM_CONFIG_3,
		 SX127X_LR_MODEM_CONFIG_3_AGC_AUTO |
			 (sx127x_lora_ldro(dev, lora) ? SX127X_LR_MODEM_CONFIG_3_LDRO : 0U)},
		{SX127X_REG_LR_PREAMBLE_MSB, (uint8_t)(lora->preamble_len >> 8)},
		{SX127X_REG_LR_PREAMBLE_LSB, (uint8_t)lora->preamble_len},
		{SX127X_REG_LR_PAYLOAD_LENGTH,
		 lora->explicit_header_disable ? lora->implicit_packet_length : UINT8_MAX},
		{SX127X_REG_LR_MAX_PAYLOAD_LENGTH, UINT8_MAX},
		{SX127X_REG_LR_DETECTION_THRESHOLD,
		 sf6 ? SX127X_LR_DETECTION_THR_SF6 : SX127X_LR_DETECTION_THR_SF7},
		{SX127X_REG_LR_SYNC_WORD, sync_word},
		{SX127X_REG_LR_HIGH_BW_OPTIMIZE_1, (lora->bandwidth == BW_500_KHZ)
							   ? SX127X_LR_HIGH_BW_OPT_1_500
							   : SX127X_LR_HIGH_BW_OPT_1_OTHER},
		{SX127X_REG_LR_INVERT_IQ_2,
		 inverted ? SX127X_LR_INVERT_IQ_2_ON : SX127X_LR_INVERT_IQ_2_OFF},
		{SX127X_REG_LR_FIFO_TX_BASE_ADDR, 0U},
		{SX127X_REG_LR_FIFO_RX_BASE_ADDR, 0U},
		{SX127X_REG_LR_IRQ_FLAGS_MASK, 0U},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(regs); i++) {
		ret = sx127x_write_reg(dev, regs[i][0], regs[i][1]);
		if (ret < 0) {
			return ret;
		}
	}

	/* SX1276/77/78/79 errata 2.1: sensitivity at 500 kHz */
	if (lora->bandwidth == BW_500_KHZ) {
		ret = sx127x_write_reg(dev, SX127X_REG_LR_HIGH_BW_OPTIMIZE_2,
				       (lora->frequency >= SX127X_HF_THRESHOLD_HZ)
					       ? SX127X_LR_HIGH_BW_OPT_2_HF
					       : SX127X_LR_HIGH_BW_OPT_2_LF);
		if (ret < 0) {
			return ret;
		}
	}

	/*
	 * SX1276/77/78/79 errata 2.3, spurious reception: below 500 kHz the receiver uses a fixed
	 * IF instead of the automatic one, and up to 41.67 kHz it is tuned one bandwidth above
	 * the channel while receiving (sx127x_lora_rx_offset()).
	 */
	ret = sx127x_update_reg(
		dev, SX127X_REG_LR_DETECT_OPTIMIZE,
		SX127X_LR_DETECT_OPTIMIZE_MASK | SX127X_LR_DETECT_OPTIMIZE_AUTO_IF,
		(sf6 ? SX127X_LR_DETECT_OPTIMIZE_SF6 : SX127X_LR_DETECT_OPTIMIZE_SF7) |
			((lora->bandwidth == BW_500_KHZ) ? SX127X_LR_DETECT_OPTIMIZE_AUTO_IF : 0U));
	if (ret < 0) {
		return ret;
	}

	if (lora->bandwidth != BW_500_KHZ) {
		ret = sx127x_write_reg(dev, SX127X_REG_LR_IF_FREQ_2, 0U);
		if (ret < 0) {
			return ret;
		}

		ret = sx127x_write_reg(dev, SX127X_REG_LR_IF_FREQ_1,
				       (lora->bandwidth == BW_7_KHZ) ? SX127X_LR_IF_FREQ_1_BW_7
				       : (bw_hz <= SX127X_LORA_IF_SHIFT_MAX_HZ)
					       ? SX127X_LR_IF_FREQ_1_BW_NARROW
					       : SX127X_LR_IF_FREQ_1_BW_WIDE);
		if (ret < 0) {
			return ret;
		}
	}

	/* One setting for both directions: inverted IQ on receive, and on transmit */
	ret = sx127x_update_reg(dev, SX127X_REG_LR_INVERT_IQ, (uint8_t)~SX127X_LR_INVERT_IQ_MASK,
				inverted ? SX127X_LR_INVERT_IQ_RX : SX127X_LR_INVERT_IQ_TX_OFF);
	if (ret < 0) {
		return ret;
	}

	data->has_config = true;
	data->lora_regs_valid = true;
	LOG_DBG("Config: freq=%u, SF=%d, BW=%u, CR=%d, power=%d", lora->frequency, lora->datarate,
		bw_hz, lora->coding_rate, lora->tx_power);

	return 0;
}

static int sx127x_lora_config(const struct device *dev, const struct lora_modem_config *config)
{
	int ret;

	ret = sx127x_lora_validate(dev, config);
	if (ret < 0) {
		return ret;
	}

	return lora_radio_configure(dev, sx127x_lora_apply, config);
}

static int sx127x_wake(const struct device *dev, enum lora_radio_op op)
{
	struct sx127x_data *data = dev->data;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP)) {
		/*
		 * A configuration is written to the sleeping radio: the TCXO stays off, and
		 * its start-up time is spent once, by the operation that follows
		 */
		if (op == LORA_RADIO_OP_CONFIG) {
			return 0;
		}

		sx127x_set_tcxo(dev, true);
		ret = data->awake ? sx127x_set_mode(dev, SX127X_OPMODE_STANDBY)
				  : sx127x_leave_sleep(dev);
		if (ret < 0) {
			return ret;
		}

		data->awake = true;
	}

	return sx127x_set_irq(dev, true);
}

static int sx127x_sleep(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	int ret;

	sx127x_set_rf_path(dev, false, false);

	if (!IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP)) {
		/* In standby between operations, the clock running */
		data->awake = true;
		return sx127x_set_mode(dev, SX127X_OPMODE_STANDBY);
	}

	(void)sx127x_set_irq(dev, false);
	ret = sx127x_set_mode(dev, SX127X_OPMODE_SLEEP);
	sx127x_set_tcxo(dev, false);
	data->awake = false;

	return ret;
}

/* Between operations kept awake: standby, the TCXO running. A radio left asleep stays asleep. */
static int sx127x_standby(const struct device *dev)
{
	struct sx127x_data *data = dev->data;

	if (!data->awake) {
		return sx127x_sleep(dev);
	}

	sx127x_set_rf_path(dev, false, false);
	(void)sx127x_set_irq(dev, false);

	return sx127x_set_mode(dev, SX127X_OPMODE_STANDBY);
}

static int sx127x_stop(const struct device *dev, enum lora_radio_op op)
{
	struct sx127x_data *data = dev->data;
	int ret;
	int err;

	data->fsk.active = false;
	ret = sx127x_set_mode(dev, SX127X_OPMODE_STANDBY);
	if (ret < 0 || op != LORA_RADIO_OP_CW) {
		return ret;
	}

	/* The continuous wave left the FSK modem set up for it, with the interrupts off */
	if (data->has_config) {
		if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
			ret = sx127x_gfsk_apply(dev, &data->gfsk_config);
		} else {
			ret = sx127x_lora_apply(dev, &data->config);
		}
	}

	err = sx127x_set_irq(dev, true);

	return (ret < 0) ? ret : err;
}

static int sx127x_irq_get(const struct device *dev, uint32_t *irq)
{
	struct sx127x_data *data = dev->data;
	uint8_t flags;
	int ret;

	*irq = 0U;

	if (!data->lora_modem) {
		if (IS_ENABLED(CONFIG_LORA_GFSK)) {
			return sx127x_gfsk_irq_get(dev, irq);
		}

		return 0;
	}

	ret = sx127x_read_reg(dev, SX127X_REG_LR_IRQ_FLAGS, &flags);
	if (ret < 0 || flags == 0U) {
		return ret;
	}

	ret = sx127x_write_reg(dev, SX127X_REG_LR_IRQ_FLAGS, flags);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("IRQ flags: 0x%02x", flags);

	if ((flags & SX127X_LR_IRQ_TX_DONE) != 0U) {
		*irq |= SX127X_IRQ_TX_DONE;
	}

	if ((flags & SX127X_LR_IRQ_RX_DONE) != 0U) {
		*irq |= SX127X_IRQ_RX_DONE;
	}

	if ((flags & SX127X_LR_IRQ_CRC_ERROR) != 0U) {
		*irq |= SX127X_IRQ_CRC_ERROR;
	}

	if ((flags & SX127X_LR_IRQ_RX_TIMEOUT) != 0U) {
		*irq |= SX127X_IRQ_TIMEOUT;
	}

	return 0;
}

static void sx127x_irq_rearm(const struct device *dev)
{
	/* GPIO interrupts re-arm after being serviced */
	ARG_UNUSED(dev);
}

static int sx127x_tx_check(const struct device *dev, uint32_t len)
{
	struct sx127x_data *data = dev->data;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_tx_check(dev, len);
	}

	if (data->config.explicit_header_disable && len != data->config.implicit_packet_length) {
		LOG_ERR("Implicit header takes %u bytes, got %u",
			data->config.implicit_packet_length, len);
		return -EINVAL;
	}

	return 0;
}

static int sx127x_tx_start(const struct device *dev, const uint8_t *buf, uint32_t len)
{
	struct sx127x_data *data = dev->data;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_tx_start(dev, buf, len);
	}

	const uint8_t regs[][2] = {
		{SX127X_REG_DIO_MAPPING, SX127X_DIO_MAPPING_LR_TX},
		{SX127X_REG_LR_IRQ_FLAGS, SX127X_LR_IRQ_ALL},
		{SX127X_REG_LR_FIFO_ADDR_PTR, 0U},
		{SX127X_REG_LR_PAYLOAD_LENGTH, (uint8_t)len},
	};

	for (size_t i = 0U; i < ARRAY_SIZE(regs); i++) {
		ret = sx127x_write_reg(dev, regs[i][0], regs[i][1]);
		if (ret < 0) {
			return ret;
		}
	}

	/* Back on the channel after a reception tuned off it */
	if (sx127x_lora_rx_offset(&data->config) != 0U) {
		ret = sx127x_set_frequency(dev, data->config.frequency);
		if (ret < 0) {
			return ret;
		}
	}

	ret = sx127x_write_regs(dev, SX127X_REG_FIFO, buf, len);
	if (ret < 0) {
		return ret;
	}

	sx127x_set_rf_path(dev, true, true);

	return sx127x_set_mode(dev, SX127X_OPMODE_TX);
}

static int sx127x_rx_prepare(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_rx_prepare(dev);
	}

	const uint8_t regs[][2] = {
		{SX127X_REG_DIO_MAPPING, SX127X_DIO_MAPPING_LR_RX},
		{SX127X_REG_LR_IRQ_FLAGS, SX127X_LR_IRQ_ALL},
		{SX127X_REG_LR_FIFO_ADDR_PTR, 0U},
	};
	uint32_t offset = sx127x_lora_rx_offset(&data->config);

	for (size_t i = 0U; i < ARRAY_SIZE(regs); i++) {
		ret = sx127x_write_reg(dev, regs[i][0], regs[i][1]);
		if (ret < 0) {
			return ret;
		}
	}

	if (offset != 0U) {
		ret = sx127x_set_frequency(dev, data->config.frequency + offset);
		if (ret < 0) {
			return ret;
		}
	}

	sx127x_set_rf_path(dev, true, false);

	return 0;
}

int sx127x_set_mode_rx(const struct device *dev)
{
	struct sx127x_data *data = dev->data;
	/* The oscillator may have started at any time within the cycle counted */
	uint32_t osc = k_us_to_cyc_ceil32(SX127X_OSC_STARTUP_US) + 1U;
	uint32_t elapsed;
	int ret;

	data->rssi_settled = false;
	ret = sx127x_set_mode(dev, SX127X_OPMODE_RX);
	data->rx_start_cyc = k_cycle_get_32();

	/* The receiver starts once the oscillator runs */
	data->rx_osc_us = 0U;
	if (data->woken) {
		elapsed = data->rx_start_cyc - data->wake_cyc;
		if (elapsed < osc) {
			data->rx_osc_us = k_cyc_to_us_ceil32(osc - elapsed);
		}

		data->woken = false;
	}

	return ret;
}

/*
 * The radio listens continuously: a reception with a timeout is ended by the common code,
 * and a LoRa receiver stays listening after a packet.
 */
static int sx127x_rx_start(const struct device *dev, uint32_t timeout_ms)
{
	struct sx127x_data *data = dev->data;

	ARG_UNUSED(timeout_ms);

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_rx_start(dev);
	}

	return sx127x_set_mode_rx(dev);
}

static int sx127x_rx_duty_cycle_start(const struct device *dev, uint32_t rx_ms, uint32_t sleep_ms)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(rx_ms);
	ARG_UNUSED(sleep_ms);

	/* Not offered by the API of this driver */
	return -ENOTSUP;
}

static int16_t sx127x_lora_rssi_offset(const struct device *dev)
{
	struct sx127x_data *data = dev->data;

	return (data->config.frequency >= SX127X_HF_THRESHOLD_HZ) ? SX127X_LORA_RSSI_OFFSET_HF
								  : SX127X_LORA_RSSI_OFFSET_LF;
}

static int sx127x_rx_read(const struct device *dev, uint32_t irq, uint8_t *buf, uint8_t size,
			  int16_t *rssi, int8_t *snr)
{
	struct sx127x_data *data = dev->data;
	uint8_t status[2];
	uint8_t addr;
	uint8_t len;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_rx_read(dev, irq, buf, size, rssi, snr);
	}

	ret = sx127x_read_regs(dev, SX127X_REG_LR_PKT_SNR_VALUE, status, sizeof(status));
	if (ret < 0) {
		return ret;
	}

	/*
	 * SNR in quarters of dB. Above the noise floor the packet strength is scaled by 16/15,
	 * below it the SNR is added to it instead.
	 */
	*snr = (int8_t)status[0] / 4;
	if ((int8_t)status[0] < 0) {
		*rssi = (int16_t)(-sx127x_lora_rssi_offset(dev) + status[1] + *snr);
	} else {
		*rssi = (int16_t)(-sx127x_lora_rssi_offset(dev) + ((status[1] * 16) / 15));
	}

	if ((irq & SX127X_IRQ_CRC_ERROR) != 0U) {
		LOG_WRN("CRC error");
		return -EIO;
	}

	ret = sx127x_read_reg(dev, SX127X_REG_LR_FIFO_RX_CURRENT, &addr);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_read_reg(dev, SX127X_REG_LR_RX_NB_BYTES, &len);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_write_reg(dev, SX127X_REG_LR_FIFO_ADDR_PTR, addr);
	if (ret < 0) {
		return ret;
	}

	len = MIN(len, size);
	ret = sx127x_read_regs(dev, SX127X_REG_FIFO, buf, len);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("RX done: %u bytes, RSSI=%d, SNR=%d", len, *rssi, *snr);

	return len;
}

/* An unmodulated carrier: the FSK modem in continuous mode without deviation */
static int sx127x_cw_start(const struct device *dev, uint32_t frequency, int8_t tx_power)
{
	static const uint8_t regs[][2] = {
		{SX127X_REG_FDEV_MSB, 0U},
		{SX127X_REG_FDEV_MSB + 1U, 0U},
		{SX127X_REG_PACKET_CONFIG_2, 0U},
	};
	struct sx127x_data *data = dev->data;
	int ret;

	ret = sx127x_check_frequency(dev, frequency);
	if (ret < 0) {
		return ret;
	}

	ret = sx127x_config_carrier(dev, false, frequency, tx_power);
	if (ret < 0) {
		return ret;
	}

	/* The deviation below is no longer the configured one, and the FSK modem is selected */
	data->gfsk_regs_valid = false;
	data->lora_regs_valid = false;

	/*
	 * In continuous mode DIO1 carries the data clock and DIO0 nothing the operation waits
	 * for: no interrupts until sx127x_stop()
	 */
	ret = sx127x_set_irq(dev, false);
	if (ret < 0) {
		return ret;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(regs); i++) {
		ret = sx127x_write_reg(dev, regs[i][0], regs[i][1]);
		if (ret < 0) {
			return ret;
		}
	}

	sx127x_set_rf_path(dev, true, true);

	return sx127x_set_mode(dev, SX127X_OPMODE_TX);
}

/* Time on air of a LoRa packet at SF6, which lora_radio_lora_airtime_ms() takes for an SX126x */
static uint32_t sx127x_lora_airtime_sf6(uint32_t bw_hz, uint8_t cr, uint32_t preamble_len,
					bool ldro, bool crc, uint32_t len)
{
	int32_t de = ldro ? 1 : 0;
	int32_t tmp = 8 * (int32_t)len - 4 * SF_6 + 28 + (crc ? 16 : 0) - 20;
	uint64_t quarters;
	uint32_t n_payload;

	tmp = MAX(tmp, 0);
	n_payload = 8U + (uint32_t)DIV_ROUND_UP(tmp, 4 * (SF_6 - 2 * de)) * (cr + 4U);
	quarters = 4ULL * ((uint64_t)preamble_len + n_payload) + 17U;

	return (uint32_t)((quarters * BIT(SF_6) * MSEC_PER_SEC + 2ULL * bw_hz) / (4ULL * bw_hz));
}

static uint32_t sx127x_airtime(const struct device *dev, uint32_t len)
{
	struct sx127x_data *data = dev->data;
	const struct lora_modem_config *lora = &data->config;
	uint32_t bw_hz;
	uint8_t bw;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_airtime(dev, len);
	}

	if (sx127x_lora_bandwidth(lora->bandwidth, &bw, &bw_hz) < 0) {
		return 0U;
	}

	if (lora->datarate == SF_6) {
		return sx127x_lora_airtime_sf6(bw_hz, lora->coding_rate, lora->preamble_len,
					       sx127x_lora_ldro(dev, lora),
					       !lora->packet_crc_disable, len);
	}

	return lora_radio_lora_airtime_ms(bw_hz, lora->datarate, lora->coding_rate,
					  lora->preamble_len, sx127x_lora_ldro(dev, lora),
					  !lora->explicit_header_disable, !lora->packet_crc_disable,
					  len);
}

void sx127x_wait_rssi(const struct device *dev, uint32_t wait_us)
{
	struct sx127x_data *data = dev->data;

	if (data->rssi_settled) {
		return;
	}

	lora_radio_wait_since(data->rx_start_cyc, data->rx_osc_us + wait_us);
	data->rssi_settled = true;
}

/*
 * Time the RSSI takes to be valid once the LoRa receiver is on. The data sheet gives the start-up
 * time of the FSK receiver only (TS_RE). Measured on an SX1276, it takes about 25 periods of the
 * bandwidth to get to the level on the channel, which reads up to 20 dB too low before. The 60 us
 * are for the synthesizer (TS_FS).
 */
static uint32_t sx127x_lora_rssi_wait_us(const struct lora_modem_config *lora)
{
	uint32_t bw_hz;
	uint8_t reg;

	if (sx127x_lora_bandwidth(lora->bandwidth, &reg, &bw_hz) < 0) {
		return 0U;
	}

	return 60U + DIV_ROUND_UP(25U * USEC_PER_SEC, bw_hz);
}

static int sx127x_rssi(const struct device *dev, int16_t *rssi)
{
	struct sx127x_data *data = dev->data;
	uint8_t val;
	int ret;

	if (IS_ENABLED(CONFIG_LORA_GFSK) && data->gfsk) {
		return sx127x_gfsk_rssi(dev, rssi);
	}

	sx127x_wait_rssi(dev, sx127x_lora_rssi_wait_us(&data->config));

	ret = sx127x_read_reg(dev, SX127X_REG_LR_RSSI_VALUE, &val);
	if (ret == 0) {
		*rssi = (int16_t)(-sx127x_lora_rssi_offset(dev) + val);
	}

	return ret;
}

static const struct lora_radio_ops sx127x_radio_ops = {
	.irq_tx_done = SX127X_IRQ_TX_DONE,
	.irq_rx_done = SX127X_IRQ_RX_DONE,
	.irq_timeout = SX127X_IRQ_TIMEOUT,
	.sleeps = IS_ENABLED(CONFIG_LORA_SX127X_NATIVE_SLEEP),
	.wake = sx127x_wake,
	.sleep = sx127x_sleep,
	.standby = sx127x_standby,
	.stop = sx127x_stop,
	.irq_get = sx127x_irq_get,
	.irq_rearm = sx127x_irq_rearm,
	.tx_check = sx127x_tx_check,
	.tx_start = sx127x_tx_start,
	.rx_prepare = sx127x_rx_prepare,
	.rx_start = sx127x_rx_start,
	.rx_duty_cycle_start = sx127x_rx_duty_cycle_start,
	.rx_read = sx127x_rx_read,
	.cw_start = sx127x_cw_start,
	.airtime = sx127x_airtime,
	.rssi = sx127x_rssi,
};

static DEVICE_API(lora, sx127x_lora_api) = {
	.config = sx127x_lora_config,
#ifdef CONFIG_LORA_GFSK
	.config_gfsk = sx127x_lora_config_gfsk,
#endif
	.send = lora_radio_send,
	.send_async = lora_radio_send_async,
	.recv = lora_radio_recv,
	.recv_async = lora_radio_recv_async,
	.airtime = lora_radio_airtime,
	.test_cw = lora_radio_test_cw,
	.rssi = lora_radio_rssi,
	.keep_awake = lora_radio_keep_awake,
};

static void sx127x_dio0_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct sx127x_data *data = CONTAINER_OF(cb, struct sx127x_data, dio0_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	lora_radio_irq(data->dev);
}

static void sx127x_dio1_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct sx127x_data *data = CONTAINER_OF(cb, struct sx127x_data, dio1_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	lora_radio_irq(data->dev);
}

static int sx127x_configure_gpio(const struct gpio_dt_spec *spec, gpio_flags_t flags)
{
	if (spec->port == NULL) {
		return 0;
	}

	if (!gpio_is_ready_dt(spec)) {
		LOG_ERR("GPIO %s not ready", spec->port->name);
		return -ENODEV;
	}

	return gpio_pin_configure_dt(spec, flags);
}

static int sx127x_gpio_init(const struct device *dev)
{
	const struct sx127x_config *config = dev->config;
	struct sx127x_data *data = dev->data;
	const struct {
		const struct gpio_dt_spec *spec;
		gpio_flags_t flags;
	} gpios[] = {
		{&config->reset, GPIO_OUTPUT_INACTIVE},
		{&config->dio0, GPIO_INPUT},
		{&config->dio1, GPIO_INPUT},
		{&config->antenna_enable, GPIO_OUTPUT_INACTIVE},
		{&config->rfi_enable, GPIO_OUTPUT_INACTIVE},
		{&config->rfo_enable, GPIO_OUTPUT_INACTIVE},
		{&config->pa_boost_enable, GPIO_OUTPUT_INACTIVE},
		{&config->tcxo_power, GPIO_OUTPUT_INACTIVE},
	};
	int ret;

	for (size_t i = 0U; i < ARRAY_SIZE(gpios); i++) {
		ret = sx127x_configure_gpio(gpios[i].spec, gpios[i].flags);
		if (ret < 0) {
			return ret;
		}
	}

	gpio_init_callback(&data->dio0_cb, sx127x_dio0_isr, BIT(config->dio0.pin));
	ret = gpio_add_callback(config->dio0.port, &data->dio0_cb);
	if (ret < 0) {
		return ret;
	}

	gpio_init_callback(&data->dio1_cb, sx127x_dio1_isr, BIT(config->dio1.pin));

	return gpio_add_callback(config->dio1.port, &data->dio1_cb);
}

static int sx127x_init(const struct device *dev)
{
	const struct sx127x_config *config = dev->config;
	struct sx127x_data *data = dev->data;
	uint8_t version;
	int ret;

	lora_radio_init(dev);
	data->dev = dev;

	if (!spi_is_ready_dt(&config->spi)) {
		LOG_ERR("SPI bus not ready");
		return -ENODEV;
	}

	ret = sx127x_gpio_init(dev);
	if (ret < 0) {
		LOG_ERR("GPIO setup failed: %d", ret);
		return ret;
	}

	/* The chip needs its clock to come out of reset */
	sx127x_set_tcxo(dev, true);

	(void)gpio_pin_set_dt(&config->reset, 1);
	k_msleep(SX127X_RESET_PULSE_MS);
	(void)gpio_pin_set_dt(&config->reset, 0);
	k_msleep(SX127X_RESET_WAIT_MS);

	ret = sx127x_read_reg(dev, SX127X_REG_VERSION, &version);
	if (ret < 0) {
		LOG_ERR("SPI access failed: %d", ret);
		return ret;
	}

	if (version != SX127X_VERSION_SX1276) {
		LOG_ERR("Unexpected version 0x%02x", version);
		return -ENODEV;
	}

	/* The FSK modem is selected out of reset */
	data->lora_modem = false;

	/* At rest until lora_config() wakes the radio */
	ret = sx127x_sleep(dev);
	if (ret < 0) {
		LOG_ERR("Initial sleep failed: %d", ret);
		return ret;
	}

	LOG_DBG("SX127x initialized");

	return 0;
}

#define SX127X_PA_OUTPUT(node_id)                                                                  \
	COND_CODE_1(UTIL_AND(DT_NODE_HAS_PROP(node_id, rfo_enable_gpios),                          \
			     DT_NODE_HAS_PROP(node_id, pa_boost_enable_gpios)),                    \
		    (SX127X_PA_AUTO),                                                              \
		    (COND_CODE_1(DT_NODE_HAS_PROP(node_id, rfo_enable_gpios), (SX127X_PA_RFO),     \
				 (COND_CODE_1(DT_NODE_HAS_PROP(node_id, pa_boost_enable_gpios),    \
					      (SX127X_PA_BOOST),                                   \
					      (DT_ENUM_IDX_OR(node_id, power_amplifier_output,     \
							      SX127X_PA_RFO)))))))

#define SX127X_INIT(node_id, freq_max)                                                             \
	BUILD_ASSERT(DT_PROP_LEN(node_id, dio_gpios) >= 2, "SX127x needs DIO0 and DIO1");          \
	BUILD_ASSERT(DT_NODE_HAS_PROP(node_id, rfo_enable_gpios) ||                                \
			     DT_NODE_HAS_PROP(node_id, pa_boost_enable_gpios) ||                   \
			     DT_NODE_HAS_PROP(node_id, power_amplifier_output),                    \
		     "SX127x needs rfo-enable-gpios, pa-boost-enable-gpios or "                    \
		     "power-amplifier-output");                                                    \
                                                                                                   \
	static struct sx127x_data sx127x_data_##node_id;                                           \
                                                                                                   \
	static const struct sx127x_config sx127x_config_##node_id = {                              \
		.common = {.ops = &sx127x_radio_ops},                                              \
		.spi = SPI_DT_SPEC_GET(node_id, SPI_WORD_SET(8) | SPI_TRANSFER_MSB),               \
		.reset = GPIO_DT_SPEC_GET(node_id, reset_gpios),                                   \
		.dio0 = GPIO_DT_SPEC_GET_BY_IDX(node_id, dio_gpios, 0),                            \
		.dio1 = GPIO_DT_SPEC_GET_BY_IDX(node_id, dio_gpios, 1),                            \
		.antenna_enable = GPIO_DT_SPEC_GET_OR(node_id, antenna_enable_gpios, {0}),         \
		.rfi_enable = GPIO_DT_SPEC_GET_OR(node_id, rfi_enable_gpios, {0}),                 \
		.rfo_enable = GPIO_DT_SPEC_GET_OR(node_id, rfo_enable_gpios, {0}),                 \
		.pa_boost_enable = GPIO_DT_SPEC_GET_OR(node_id, pa_boost_enable_gpios, {0}),       \
		.tcxo_power = GPIO_DT_SPEC_GET_OR(node_id, tcxo_power_gpios, {0}),                 \
		.freq_max_hz = (freq_max),                                                         \
		.tcxo_startup_delay_ms = DT_PROP_OR(node_id, tcxo_power_startup_delay_ms, 0),      \
		.pa_output = SX127X_PA_OUTPUT(node_id),                                            \
		.force_ldro = DT_PROP(node_id, force_ldro),                                        \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_DEFINE(node_id, sx127x_init, NULL, &sx127x_data_##node_id,                       \
			 &sx127x_config_##node_id, POST_KERNEL, CONFIG_LORA_INIT_PRIORITY,         \
			 &sx127x_lora_api);

/* SX1276: 137 to 1020 MHz */
DT_FOREACH_STATUS_OKAY_VARGS(semtech_sx1276, SX127X_INIT, 1020000000U)
/* SX1278: 137 to 525 MHz */
DT_FOREACH_STATUS_OKAY_VARGS(semtech_sx1278, SX127X_INIT, 525000000U)
