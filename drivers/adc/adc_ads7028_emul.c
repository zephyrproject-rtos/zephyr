/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * Emulator for the Texas Instruments ADS7028 8 channel 12 bit SAR ADC with SPI interface.
 * Every conversion returns a random voltage of the channel. The random numbers come from
 * a xorshift32 generator, so a run can be repeated with the same seed.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_ads7028

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/adc/ads7028_emul.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#ifdef CONFIG_EMUL_ADS7028_SHELL
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>
#endif

LOG_MODULE_REGISTER(emul_ads7028, CONFIG_ADC_LOG_LEVEL);

/** @name SPI opcodes
 * @{
 */
#define ADS7028_OP_NOP     0x00
#define ADS7028_OP_RD_REG  0x10
#define ADS7028_OP_WR_REG  0x08
#define ADS7028_OP_SET_BIT 0x18
#define ADS7028_OP_CLR_BIT 0x20
/** @} */

/** @name Register addresses
 * @{
 */
#define ADS7028_REG_SYSTEM_STATUS   0x00
#define ADS7028_REG_GENERAL_CFG     0x01
#define ADS7028_REG_DATA_CFG        0x02
#define ADS7028_REG_OSR_CFG         0x03
#define ADS7028_REG_SEQUENCE_CFG    0x10
#define ADS7028_REG_CHANNEL_SEL     0x11
#define ADS7028_REG_AUTO_SEQ_CH_SEL 0x12
/** @} */

#define ADS7028_SYSTEM_STATUS_RSVD       BIT(7)
#define ADS7028_SYSTEM_STATUS_CRC_ERR_IN BIT(1)
#define ADS7028_SYSTEM_STATUS_BOR        BIT(0)
/** Status bits that are cleared by writing 1 */
#define ADS7028_SYSTEM_STATUS_W1C (ADS7028_SYSTEM_STATUS_CRC_ERR_IN | ADS7028_SYSTEM_STATUS_BOR)

#define ADS7028_GENERAL_CFG_CRC_EN BIT(6)
#define ADS7028_GENERAL_CFG_CAL    BIT(1)
#define ADS7028_GENERAL_CFG_RST    BIT(0)

#define ADS7028_DATA_CFG_FIX_PAT       BIT(7)
#define ADS7028_DATA_CFG_APPEND_STATUS GENMASK(5, 4)

#define ADS7028_OSR_CFG_OSR GENMASK(2, 0)

#define ADS7028_SEQUENCE_CFG_SEQ_START BIT(4)
#define ADS7028_SEQUENCE_CFG_SEQ_MODE  GENMASK(1, 0)
#define ADS7028_SEQ_MODE_AUTO          1

#define ADS7028_CHANNEL_SEL_MANUAL_CHID GENMASK(3, 0)

#define ADS7028_APPEND_CHANNEL_ID   1
#define ADS7028_APPEND_STATUS_FLAGS 2
/** Appended status flags {1, 0, CRCERR_IN, ALERT} without the variable bits */
#define ADS7028_STATUS_FLAGS_FIXED  BIT(3)

/** Value of the fixed pattern mode (DATA_CFG.FIX_PAT) */
#define ADS7028_FIXED_PATTERN 0xA5A

#define ADS7028_FRAME_LEN     3
#define ADS7028_FRAME_LEN_CRC 4
#define ADS7028_CRC_SEED      0xFF

/** Reset value of SYSTEM_STATUS, the BOR flag is set after power up and reset */
#define ADS7028_SYSTEM_STATUS_RESET (ADS7028_SYSTEM_STATUS_RSVD | ADS7028_SYSTEM_STATUS_BOR)

/** Used for channels without zephyr,vref-mv in the devicetree */
#define ADS7028_EMUL_DEFAULT_VREF_MV 3300

/** @brief Constant configuration of an emulator instance. */
struct ads7028_emul_cfg {
	/** Reference voltage (AVDD) of every channel in mV, 0 if not given in the devicetree. */
	uint16_t vref_mv[ADS7028_EMUL_NUM_CHANNELS];
};

/** @brief Runtime data of an emulator instance. */
struct ads7028_emul_data {
	/** Register file. */
	uint8_t reg[256];
	/** Lower limit of the random voltage of every channel in uV. */
	uint32_t min_uv[ADS7028_EMUL_NUM_CHANNELS];
	/** Upper limit of the random voltage of every channel in uV. */
	uint32_t max_uv[ADS7028_EMUL_NUM_CHANNELS];
	/** Channel of the next conversion while the auto sequence runs. */
	uint8_t seq_channel;
	/** State of the random number generator. */
	uint32_t rand_state;
	/** Data clocked out in the next frame. */
	uint8_t out[ADS7028_FRAME_LEN_CRC];
	/** Serializes SPI transfers and range updates. */
	struct k_spinlock lock;
};

/**
 * @brief Put all registers to their reset values.
 *
 * @param data Emulator data.
 */
static void ads7028_emul_reset(struct ads7028_emul_data *data)
{
	memset(data->reg, 0, sizeof(data->reg));
	data->reg[ADS7028_REG_SYSTEM_STATUS] = ADS7028_SYSTEM_STATUS_RESET;
	data->seq_channel = 0;
}

/**
 * @brief Lowest channel of a channel mask.
 *
 * @param mask Channel mask, 0 is treated as channel 0.
 *
 * @return Channel number.
 */
static uint8_t ads7028_emul_first_channel(uint8_t mask)
{
	if (mask == 0) {
		return 0;
	}

	return (uint8_t)find_lsb_set(mask) - 1;
}

/**
 * @brief Channel of the conversion that starts at the end of the current frame.
 *
 * Advances the auto sequencer to the next enabled channel.
 *
 * @param data Emulator data.
 *
 * @return Channel number.
 */
static uint8_t ads7028_emul_next_channel(struct ads7028_emul_data *data)
{
	uint8_t seq_cfg = data->reg[ADS7028_REG_SEQUENCE_CFG];
	uint8_t mask = data->reg[ADS7028_REG_AUTO_SEQ_CH_SEL];
	uint8_t channel;

	if ((FIELD_GET(ADS7028_SEQUENCE_CFG_SEQ_MODE, seq_cfg) != ADS7028_SEQ_MODE_AUTO) ||
	    ((seq_cfg & ADS7028_SEQUENCE_CFG_SEQ_START) == 0) || (mask == 0)) {
		return FIELD_GET(ADS7028_CHANNEL_SEL_MANUAL_CHID,
				 data->reg[ADS7028_REG_CHANNEL_SEL]) %
		       ADS7028_EMUL_NUM_CHANNELS;
	}

	channel = data->seq_channel;

	/* Search the next enabled channel, wrap around at the end of the mask */
	do {
		data->seq_channel = (data->seq_channel + 1) % ADS7028_EMUL_NUM_CHANNELS;
	} while ((mask & BIT(data->seq_channel)) == 0);

	return channel;
}

/**
 * @brief Next random number (xorshift32).
 *
 * @param data Emulator data.
 *
 * @return Random number.
 */
static uint32_t ads7028_emul_rand(struct ads7028_emul_data *data)
{
	uint32_t x = data->rand_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	data->rand_state = x;

	return x;
}

/**
 * @brief Reference voltage of a channel.
 *
 * @param cfg     Emulator configuration.
 * @param channel Channel number.
 *
 * @return Reference voltage in mV.
 */
static uint32_t ads7028_emul_vref_mv(const struct ads7028_emul_cfg *cfg, uint8_t channel)
{
	if (cfg->vref_mv[channel] == 0) {
		return ADS7028_EMUL_DEFAULT_VREF_MV;
	}

	return cfg->vref_mv[channel];
}

/**
 * @brief Random conversion result of a channel.
 *
 * @param target  Emulator instance.
 * @param channel Channel number.
 * @param bits    Resolution of the result (12 or 16 bit).
 *
 * @return Conversion code.
 */
static uint16_t ads7028_emul_convert(const struct emul *target, uint8_t channel, uint8_t bits)
{
	const struct ads7028_emul_cfg *cfg = target->cfg;
	struct ads7028_emul_data *data = target->data;
	uint32_t vref_uv = ads7028_emul_vref_mv(cfg, channel) * 1000U;
	uint32_t full_scale = BIT(bits) - 1U;
	uint32_t span = data->max_uv[channel] - data->min_uv[channel];
	uint32_t voltage_uv = data->min_uv[channel];
	uint64_t code;

	if (span > 0) {
		voltage_uv += (uint32_t)(ads7028_emul_rand(data) % ((uint64_t)span + 1U));
	}

	code = ((uint64_t)voltage_uv * BIT(bits)) / vref_uv;

	return (uint16_t)MIN(code, full_scale);
}

/**
 * @brief Prepare the data of the next frame with a conversion result.
 *
 * @param target  Emulator instance.
 * @param channel Channel of the conversion.
 */
static void ads7028_emul_output_sample(const struct emul *target, uint8_t channel)
{
	struct ads7028_emul_data *data = target->data;
	uint8_t data_cfg = data->reg[ADS7028_REG_DATA_CFG];
	bool averaging = false;
	uint8_t append = 0;
	uint16_t code;

	if (FIELD_GET(ADS7028_OSR_CFG_OSR, data->reg[ADS7028_REG_OSR_CFG]) > 0) {
		averaging = true;
	}

	switch (FIELD_GET(ADS7028_DATA_CFG_APPEND_STATUS, data_cfg)) {
	case ADS7028_APPEND_CHANNEL_ID: {
		append = channel;
		break;
	}
	case ADS7028_APPEND_STATUS_FLAGS: {
		append = ADS7028_STATUS_FLAGS_FIXED;
		if ((data->reg[ADS7028_REG_SYSTEM_STATUS] & ADS7028_SYSTEM_STATUS_CRC_ERR_IN) !=
		    0) {
			append |= ADS7028_SYSTEM_STATUS_CRC_ERR_IN;
		}
		break;
	}
	default: {
		break;
	}
	}

	memset(data->out, 0, sizeof(data->out));

	if (averaging == true) {
		if ((data_cfg & ADS7028_DATA_CFG_FIX_PAT) != 0) {
			code = ADS7028_FIXED_PATTERN << 4;
		} else {
			code = ads7028_emul_convert(target, channel, 16);
		}

		sys_put_be24(((uint32_t)code << 8) | ((uint32_t)append << 4), data->out);
	} else {
		if ((data_cfg & ADS7028_DATA_CFG_FIX_PAT) != 0) {
			code = ADS7028_FIXED_PATTERN;
		} else {
			code = ads7028_emul_convert(target, channel, 12);
		}

		sys_put_be16((code << 4) | append, data->out);
	}

	if ((data->reg[ADS7028_REG_GENERAL_CFG] & ADS7028_GENERAL_CFG_CRC_EN) != 0) {
		size_t len = 2;

		if (averaging == true) {
			len = 3;
		}

		data->out[len] = crc8_ccitt(ADS7028_CRC_SEED, data->out, len);
	}
}

/**
 * @brief Prepare the data of the next frame with a register value.
 *
 * @param data Emulator data.
 * @param reg  Register address.
 */
static void ads7028_emul_output_reg(struct ads7028_emul_data *data, uint8_t reg)
{
	memset(data->out, 0, sizeof(data->out));
	data->out[0] = data->reg[reg];

	if ((data->reg[ADS7028_REG_GENERAL_CFG] & ADS7028_GENERAL_CFG_CRC_EN) != 0) {
		data->out[1] = crc8_ccitt(ADS7028_CRC_SEED, data->out, 1);
	}
}

/**
 * @brief Write a register and run the side effects of the write.
 *
 * @param data  Emulator data.
 * @param reg   Register address.
 * @param value New register value.
 */
static void ads7028_emul_reg_write(struct ads7028_emul_data *data, uint8_t reg, uint8_t value)
{
	uint8_t old = data->reg[reg];

	switch (reg) {
	case ADS7028_REG_SYSTEM_STATUS: {
		/* Only the flags can be cleared, by writing 1 */
		data->reg[reg] = old & ~(value & ADS7028_SYSTEM_STATUS_W1C);
		break;
	}
	case ADS7028_REG_GENERAL_CFG: {
		if ((value & ADS7028_GENERAL_CFG_RST) != 0) {
			ads7028_emul_reset(data);

			return;
		}

		/* The calibration finishes immediately, so CAL always reads 0 */
		data->reg[reg] = value & ~(ADS7028_GENERAL_CFG_CAL | ADS7028_GENERAL_CFG_RST);
		break;
	}
	case ADS7028_REG_SEQUENCE_CFG: {
		data->reg[reg] = value;

		/* A started sequence begins with the lowest enabled channel */
		if (((old & ADS7028_SEQUENCE_CFG_SEQ_START) == 0) &&
		    ((value & ADS7028_SEQUENCE_CFG_SEQ_START) != 0)) {
			data->seq_channel =
				ads7028_emul_first_channel(data->reg[ADS7028_REG_AUTO_SEQ_CH_SEL]);
		}
		break;
	}
	default: {
		data->reg[reg] = value;
		break;
	}
	}
}

/**
 * @brief Handle one SPI frame (CS low until CS high).
 *
 * Clocks out the data prepared by the previous frame. At the end of the frame (CS rising
 * edge) a conversion of the channel selected before this frame starts, then the command
 * is executed.
 *
 * @param target Emulator instance.
 * @param tx     Data sent by the host, NULL if nothing was sent.
 * @param rx     Buffer for the device output, NULL if not read.
 * @param len    Frame length in bytes.
 *
 * @retval 0 on success.
 */
static int ads7028_emul_frame(const struct emul *target, const uint8_t *tx, uint8_t *rx, size_t len)
{
	struct ads7028_emul_data *data = target->data;
	uint8_t cmd[ADS7028_FRAME_LEN_CRC] = {0};
	bool crc = false;
	bool valid = true;
	uint8_t channel;

	if ((data->reg[ADS7028_REG_GENERAL_CFG] & ADS7028_GENERAL_CFG_CRC_EN) != 0) {
		crc = true;
	}

	if (rx != NULL) {
		memset(rx, 0, len);
		memcpy(rx, data->out, MIN(len, sizeof(data->out)));
	}

	if (tx != NULL) {
		memcpy(cmd, tx, MIN(len, sizeof(cmd)));
	}

	if (crc == true) {
		if ((len < ADS7028_FRAME_LEN_CRC) ||
		    (crc8_ccitt(ADS7028_CRC_SEED, cmd, ADS7028_FRAME_LEN) !=
		     cmd[ADS7028_FRAME_LEN])) {
			LOG_WRN("CRC error in frame %02x %02x %02x", cmd[0], cmd[1], cmd[2]);

			data->reg[ADS7028_REG_SYSTEM_STATUS] |= ADS7028_SYSTEM_STATUS_CRC_ERR_IN;
			valid = false;
		}
	} else if (len < ADS7028_FRAME_LEN) {
		/* A short frame only clocks out data */
		valid = false;
	} else {
		/* A frame without CRC needs no further check */
	}

	/* The conversion uses the configuration from before this frame */
	channel = ads7028_emul_next_channel(data);
	ads7028_emul_output_sample(target, channel);

	if (valid == false) {
		return 0;
	}

	switch (cmd[0]) {
	case ADS7028_OP_NOP: {
		break;
	}
	case ADS7028_OP_RD_REG: {
		ads7028_emul_output_reg(data, cmd[1]);
		break;
	}
	case ADS7028_OP_WR_REG: {
		ads7028_emul_reg_write(data, cmd[1], cmd[2]);
		break;
	}
	case ADS7028_OP_SET_BIT: {
		ads7028_emul_reg_write(data, cmd[1], data->reg[cmd[1]] | cmd[2]);
		break;
	}
	case ADS7028_OP_CLR_BIT: {
		ads7028_emul_reg_write(data, cmd[1], data->reg[cmd[1]] & ~cmd[2]);
		break;
	}
	default: {
		LOG_WRN("Unknown opcode 0x%02x", cmd[0]);
		break;
	}
	}

	/* A change of the CRC setting also applies to the data of the next frame */
	if ((cmd[0] != ADS7028_OP_RD_REG) &&
	    (crc != ((data->reg[ADS7028_REG_GENERAL_CFG] & ADS7028_GENERAL_CFG_CRC_EN) != 0))) {
		ads7028_emul_output_sample(target, channel);
	}

	return 0;
}

/**
 * @brief SPI emulator API io, every transfer is one frame.
 *
 * @param target  Emulator instance.
 * @param config  SPI configuration (unused).
 * @param tx_bufs Data sent by the host, or NULL.
 * @param rx_bufs Buffers for the device output, or NULL.
 *
 * @retval 0 on success.
 * @retval -EINVAL if the frame is longer than a frame with CRC.
 */
static int ads7028_emul_io(const struct emul *target, const struct spi_config *config,
			   const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	struct ads7028_emul_data *data = target->data;
	uint8_t tx[ADS7028_FRAME_LEN_CRC] = {0};
	uint8_t rx[ADS7028_FRAME_LEN_CRC];
	const uint8_t *tx_frame = NULL;
	uint8_t *rx_frame = NULL;
	size_t tx_len = 0;
	size_t rx_len = 0;
	size_t len;
	k_spinlock_key_t key;

	ARG_UNUSED(config);

	/* Collect the scattered buffers into one frame */
	if (tx_bufs != NULL) {
		tx_frame = tx;

		for (size_t i = 0; i < tx_bufs->count; i++) {
			const struct spi_buf *buf = &tx_bufs->buffers[i];

			if ((tx_len + buf->len) > sizeof(tx)) {
				return -EINVAL;
			}

			if (buf->buf != NULL) {
				memcpy(&tx[tx_len], buf->buf, buf->len);
			}
			tx_len += buf->len;
		}
	}

	if (rx_bufs != NULL) {
		rx_frame = rx;

		for (size_t i = 0; i < rx_bufs->count; i++) {
			rx_len += rx_bufs->buffers[i].len;
		}

		if (rx_len > sizeof(rx)) {
			return -EINVAL;
		}
	}

	len = MAX(tx_len, rx_len);

	key = k_spin_lock(&data->lock);
	(void)ads7028_emul_frame(target, tx_frame, rx_frame, len);
	k_spin_unlock(&data->lock, key);

	if (rx_bufs != NULL) {
		size_t pos = 0;

		for (size_t i = 0; i < rx_bufs->count; i++) {
			const struct spi_buf *buf = &rx_bufs->buffers[i];

			if (buf->buf != NULL) {
				memcpy(buf->buf, &rx[pos], buf->len);
			}
			pos += buf->len;
		}
	}

	return 0;
}

int ads7028_emul_set_range(const struct emul *target, uint8_t channel, uint32_t min_uv,
			   uint32_t max_uv)
{
	struct ads7028_emul_data *data = target->data;
	k_spinlock_key_t key;

	if ((channel >= ADS7028_EMUL_NUM_CHANNELS) || (min_uv > max_uv)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	data->min_uv[channel] = min_uv;
	data->max_uv[channel] = max_uv;
	k_spin_unlock(&data->lock, key);

	return 0;
}

int ads7028_emul_get_range(const struct emul *target, uint8_t channel, uint32_t *min_uv,
			   uint32_t *max_uv)
{
	struct ads7028_emul_data *data = target->data;
	k_spinlock_key_t key;

	if (channel >= ADS7028_EMUL_NUM_CHANNELS) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	*min_uv = data->min_uv[channel];
	*max_uv = data->max_uv[channel];
	k_spin_unlock(&data->lock, key);

	return 0;
}

/**
 * @brief Emulator init, power up state with the full input range on all channels.
 *
 * @param target Emulator instance.
 * @param parent SPI bus device (unused).
 *
 * @retval 0 always.
 */
static int ads7028_emul_init(const struct emul *target, const struct device *parent)
{
	const struct ads7028_emul_cfg *cfg = target->cfg;
	struct ads7028_emul_data *data = target->data;

	ARG_UNUSED(parent);

	ads7028_emul_reset(data);

	/* xorshift needs a seed other than 0, every instance gets its own sequence */
	data->rand_state = CONFIG_EMUL_ADS7028_RANDOM_SEED + target->bus.spi->chipsel;
	if (data->rand_state == 0) {
		data->rand_state = 1;
	}

	for (uint8_t ch = 0; ch < ADS7028_EMUL_NUM_CHANNELS; ch++) {
		data->min_uv[ch] = 0;
		data->max_uv[ch] = ads7028_emul_vref_mv(cfg, ch) * 1000U;
	}

	ads7028_emul_output_sample(target, 0);

	return 0;
}

static const struct spi_emul_api ads7028_emul_api = {
	.io = ads7028_emul_io,
};

#ifdef CONFIG_EMUL_ADS7028_SHELL

/**
 * @brief Find an ADS7028 emulator by device name.
 *
 * @param sh   Shell for error messages.
 * @param name Device name, e.g. adc@0.
 *
 * @return Emulator, or NULL if there is no ADS7028 emulator with this name.
 */
static const struct emul *ads7028_emul_shell_get(const struct shell *sh, const char *name)
{
	const struct emul *target = emul_get_binding(name);

	if ((target == NULL) || (target->init != ads7028_emul_init)) {
		shell_error(sh, "%s is not an ADS7028 emulator", name);

		return NULL;
	}

	return target;
}

/**
 * @brief Parse a channel number.
 *
 * @param sh      Shell for error messages.
 * @param str     Argument.
 * @param channel Parsed channel.
 *
 * @retval 0 on success.
 * @retval -EINVAL on invalid channel.
 */
static int ads7028_emul_shell_channel(const struct shell *sh, const char *str, uint8_t *channel)
{
	int err = 0;
	unsigned long value = shell_strtoul(str, 10, &err);

	if ((err != 0) || (value >= ADS7028_EMUL_NUM_CHANNELS)) {
		shell_error(sh, "Invalid channel %s, use 0 to %u", str,
			    ADS7028_EMUL_NUM_CHANNELS - 1);

		return -EINVAL;
	}

	*channel = (uint8_t)value;

	return 0;
}

/**
 * @brief Parse a voltage in mV with up to three decimal places, e.g. 1250 or 1250.125.
 *
 * @param sh  Shell for error messages.
 * @param str Argument.
 * @param uv  Parsed voltage in uV.
 *
 * @retval 0 on success.
 * @retval -EINVAL on invalid voltage.
 */
static int ads7028_emul_shell_voltage(const struct shell *sh, const char *str, uint32_t *uv)
{
	uint64_t value = 0;
	int decimals = -1;

	for (const char *c = str; *c != '\0'; c++) {
		if ((*c == '.') && (decimals < 0)) {
			decimals = 0;
			continue;
		}

		if ((*c < '0') || (*c > '9') || (decimals >= 3)) {
			goto invalid;
		}

		value = (value * 10U) + (uint64_t)(*c - '0');
		if (decimals >= 0) {
			decimals++;
		}

		if (value > UINT32_MAX) {
			goto invalid;
		}
	}

	if ((str[0] == '\0') || (decimals == 0)) {
		goto invalid;
	}

	for (int i = MAX(decimals, 0); i < 3; i++) {
		value *= 10U;
	}

	if (value > UINT32_MAX) {
		goto invalid;
	}

	*uv = (uint32_t)value;

	return 0;

invalid:
	shell_error(sh, "Invalid voltage %s, use mV with up to 3 decimal places", str);

	return -EINVAL;
}

/**
 * @brief Command handler: ads7028_emul set <device> <channel> <mV>
 */
static int ads7028_emul_cmd_set(const struct shell *sh, size_t argc, char **argv)
{
	const struct emul *target = ads7028_emul_shell_get(sh, argv[1]);
	uint8_t channel;
	uint32_t uv;

	ARG_UNUSED(argc);

	if ((target == NULL) || (ads7028_emul_shell_channel(sh, argv[2], &channel) < 0) ||
	    (ads7028_emul_shell_voltage(sh, argv[3], &uv) < 0)) {
		return -EINVAL;
	}

	return ads7028_emul_set_range(target, channel, uv, uv);
}

/**
 * @brief Command handler: ads7028_emul range <device> <channel> <min mV> <max mV>
 */
static int ads7028_emul_cmd_range(const struct shell *sh, size_t argc, char **argv)
{
	const struct emul *target = ads7028_emul_shell_get(sh, argv[1]);
	uint8_t channel;
	uint32_t min_uv;
	uint32_t max_uv;

	ARG_UNUSED(argc);

	if ((target == NULL) || (ads7028_emul_shell_channel(sh, argv[2], &channel) < 0) ||
	    (ads7028_emul_shell_voltage(sh, argv[3], &min_uv) < 0) ||
	    (ads7028_emul_shell_voltage(sh, argv[4], &max_uv) < 0)) {
		return -EINVAL;
	}

	if (min_uv > max_uv) {
		shell_error(sh, "Minimum is above maximum");

		return -EINVAL;
	}

	return ads7028_emul_set_range(target, channel, min_uv, max_uv);
}

/**
 * @brief Command handler: ads7028_emul show <device>
 */
static int ads7028_emul_cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	const struct emul *target = ads7028_emul_shell_get(sh, argv[1]);
	const struct ads7028_emul_cfg *cfg;

	ARG_UNUSED(argc);

	if (target == NULL) {
		return -EINVAL;
	}

	cfg = target->cfg;

	shell_print(sh, "Channel   Vref [mV]   Min [mV]     Max [mV]");

	for (uint8_t ch = 0; ch < ADS7028_EMUL_NUM_CHANNELS; ch++) {
		uint32_t min_uv;
		uint32_t max_uv;
		const char *mark = "";

		(void)ads7028_emul_get_range(target, ch, &min_uv, &max_uv);
		if (min_uv == max_uv) {
			mark = "   (fixed)";
		}

		shell_print(sh, "%7u   %9u   %4u.%03u   %4u.%03u%s", ch,
			    ads7028_emul_vref_mv(cfg, ch), min_uv / 1000U, min_uv % 1000U,
			    max_uv / 1000U, max_uv % 1000U, mark);
	}

	return 0;
}

/**
 * @brief Tab completion with the names of all ADS7028 emulators.
 *
 * @param idx   Index of the requested entry.
 * @param entry Entry to fill, syntax is NULL after the last emulator.
 */
static void ads7028_emul_device_get(size_t idx, struct shell_static_entry *entry)
{
	size_t n = 0;

	entry->syntax = NULL;
	entry->handler = NULL;
	entry->help = NULL;
	entry->subcmd = NULL;

	STRUCT_SECTION_FOREACH(emul, target) {
		if (target->init != ads7028_emul_init) {
			continue;
		}

		if (n == idx) {
			entry->syntax = target->dev->name;

			return;
		}

		n++;
	}
}

SHELL_DYNAMIC_CMD_CREATE(dsub_ads7028_emul_device, ads7028_emul_device_get);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_ads7028_emul,
			       SHELL_CMD_ARG(set, &dsub_ads7028_emul_device,
					     "Fixed voltage of a channel\n"
					     "Usage: set <device> <channel> <mV>",
					     ads7028_emul_cmd_set, 4, 0),
			       SHELL_CMD_ARG(range, &dsub_ads7028_emul_device,
					     "Range of the random voltage of a channel\n"
					     "Usage: range <device> <channel> <min mV> <max mV>",
					     ads7028_emul_cmd_range, 5, 0),
			       SHELL_CMD_ARG(show, &dsub_ads7028_emul_device,
					     "Show the voltage ranges of all channels\n"
					     "Usage: show <device>",
					     ads7028_emul_cmd_show, 2, 0),
			       SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(ads7028_emul, &sub_ads7028_emul, "ADS7028 emulator", NULL);

#endif /* CONFIG_EMUL_ADS7028_SHELL */

#define ADS7028_EMUL_VREF(node_id) [DT_REG_ADDR(node_id)] = DT_PROP_OR(node_id, zephyr_vref_mv, 0),

#define ADS7028_EMUL_INIT(n)                                                                       \
	static const struct ads7028_emul_cfg ads7028_emul_cfg_##n = {                              \
		.vref_mv = {DT_INST_FOREACH_CHILD_STATUS_OKAY(n, ADS7028_EMUL_VREF)},              \
	};                                                                                         \
                                                                                                   \
	static struct ads7028_emul_data ads7028_emul_data_##n;                                     \
                                                                                                   \
	EMUL_DT_INST_DEFINE(n, ads7028_emul_init, &ads7028_emul_data_##n, &ads7028_emul_cfg_##n,   \
			    &ads7028_emul_api, NULL);

DT_INST_FOREACH_STATUS_OKAY(ADS7028_EMUL_INIT)
