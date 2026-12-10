/*
 * Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
 *
 * Emulator of the TI ADS1120 and ADS1220 on a zephyr,spi-emul-controller bus.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/adc/ads1220_emul.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

/* Same values as in the driver */
#define ADS1220_REG_COUNT          4
#define ADS1220_REF_INTERNAL_UV    2048000
#define ADS1220_CMD_RESET          0x06U
#define ADS1220_CMD_START          0x08U
#define ADS1220_CMD_RDATA          0x10U
#define ADS1220_CMD_RREG(reg, num) (0x20U | ((reg) << 2) | ((num) - 1U))
#define ADS1220_CMD_WREG(reg, num) (0x40U | ((reg) << 2) | ((num) - 1U))
#define ADS1220_CMD_RREG_WREG_MASK 0xF0U
#define ADS1220_CMD_RDATA_MASK     0xF0U
#define ADS1220_REG0_MUX           GENMASK(7, 4)
#define ADS1220_REG0_GAIN          GENMASK(3, 1)
#define ADS1220_MUX_AIN0_AVSS      0x8U
#define ADS1220_MUX_REF_MONITOR    0xCU
#define ADS1220_MUX_SUPPLY_MONITOR 0xDU
#define ADS1220_REG2_VREF          GENMASK(7, 6)
#define ADS1220_VREF_EXTERNAL0     0x1U
#define ADS1220_VREF_EXTERNAL1     0x2U
#define ADS1220_VREF_SUPPLY        0x3U

LOG_MODULE_REGISTER(ads1220_emul, CONFIG_ADC_LOG_LEVEL);

/** Analog supply after init in uV */
#define ADS1220_EMUL_AVDD_UV 3300000

/** Bytes of a command response that can be pending, 4 registers or a 24 bit result */
#define ADS1220_EMUL_OUT_MAX ADS1220_REG_COUNT

/** Configuration of an emulated device */
struct ads1220_emul_cfg {
	/** Resolution of the results in bits, 16 or 24 */
	uint8_t resolution;
};

/** State of an emulated device */
struct ads1220_emul_data {
	/** Configuration registers */
	uint8_t reg[ADS1220_REG_COUNT];
	/** Voltages of the inputs in uV */
	int32_t input_uv[ADS1220_EMUL_INPUT_COUNT];
	/** Result of the last conversion */
	int32_t result;
	/** Number of RESET commands */
	uint32_t resets;
	/** Number of START/SYNC commands */
	uint32_t starts;
	/** RREG commands to corrupt */
	uint8_t corrupt_readbacks;
	/** Transfers with RDATA to corrupt */
	uint8_t corrupt_reads;
	/** RDATA results per corrupted transfer */
	uint8_t corrupt_copies;
};

/** State of one SPI transfer */
struct ads1220_emul_xfer {
	/** Bytes the device shifts out next */
	uint8_t out[ADS1220_EMUL_OUT_MAX];
	/** Number of bytes in out */
	uint8_t out_len;
	/** Next byte of out */
	uint8_t out_pos;
	/** Bytes on DIN that are not decoded, the device shifts out a response */
	uint8_t skip;
	/** Register for the next byte of WREG */
	uint8_t wreg_reg;
	/** Remaining bytes of WREG */
	uint8_t wreg_left;
	/** RDATA results of this transfer */
	uint8_t rdata;
	/** The transfer is corrupted */
	bool corrupt;
};

/**
 * @brief Pointer to a byte of a buffer set.
 *
 * @param set Buffer set or NULL.
 * @param idx Byte index over all buffers.
 *
 * @return Pointer to the byte, NULL if the set is shorter or the buffer has no memory.
 */
static uint8_t *ads1220_emul_byte(const struct spi_buf_set *set, size_t idx)
{
	if (set == NULL) {
		return NULL;
	}

	for (size_t i = 0; i < set->count; i++) {
		if (idx < set->buffers[i].len) {
			if (set->buffers[i].buf == NULL) {
				return NULL;
			}

			return &((uint8_t *)set->buffers[i].buf)[idx];
		}

		idx -= set->buffers[i].len;
	}

	return NULL;
}

/**
 * @brief Total length of a buffer set.
 *
 * @param set Buffer set or NULL.
 *
 * @return Length in bytes.
 */
static size_t ads1220_emul_len(const struct spi_buf_set *set)
{
	size_t len = 0;

	if (set == NULL) {
		return 0;
	}

	for (size_t i = 0; i < set->count; i++) {
		len += set->buffers[i].len;
	}

	return len;
}

/**
 * @brief Reference voltage of the configuration.
 *
 * @param data Emulator state.
 *
 * @return Reference in uV.
 */
static int32_t ads1220_emul_vref(const struct ads1220_emul_data *data)
{
	const int32_t *in = data->input_uv;

	switch (FIELD_GET(ADS1220_REG2_VREF, data->reg[2])) {
	case ADS1220_VREF_EXTERNAL0:
		return in[ADS1220_EMUL_REFP0] - in[ADS1220_EMUL_REFN0];
	case ADS1220_VREF_EXTERNAL1:
		return in[ADS1220_EMUL_AIN0] - in[ADS1220_EMUL_AIN3];
	case ADS1220_VREF_SUPPLY:
		return in[ADS1220_EMUL_AVDD];
	default:
		return ADS1220_REF_INTERNAL_UV;
	}
}

/**
 * @brief Convert with the configuration and the voltages of this moment.
 *
 * @param target Emulator of the device.
 */
static void ads1220_emul_convert(const struct emul *target)
{
	const struct ads1220_emul_cfg *cfg = target->cfg;
	struct ads1220_emul_data *data = target->data;
	int64_t full_scale = BIT64(cfg->resolution - 1);
	static const uint8_t pairs[][2] = {
		{ADS1220_EMUL_AIN0, ADS1220_EMUL_AIN1}, {ADS1220_EMUL_AIN0, ADS1220_EMUL_AIN2},
		{ADS1220_EMUL_AIN0, ADS1220_EMUL_AIN3}, {ADS1220_EMUL_AIN1, ADS1220_EMUL_AIN2},
		{ADS1220_EMUL_AIN1, ADS1220_EMUL_AIN3}, {ADS1220_EMUL_AIN2, ADS1220_EMUL_AIN3},
		{ADS1220_EMUL_AIN1, ADS1220_EMUL_AIN0}, {ADS1220_EMUL_AIN3, ADS1220_EMUL_AIN2},
	};
	const int32_t *in = data->input_uv;
	uint8_t mux = FIELD_GET(ADS1220_REG0_MUX, data->reg[0]);
	int64_t gain = BIT(FIELD_GET(ADS1220_REG0_GAIN, data->reg[0]));
	int32_t vref = ads1220_emul_vref(data);
	int64_t vin;
	int64_t code;

	if (mux < ARRAY_SIZE(pairs)) {
		vin = (int64_t)in[pairs[mux][0]] - in[pairs[mux][1]];
	} else if (mux < ADS1220_MUX_REF_MONITOR) {
		vin = in[ADS1220_EMUL_AIN0 + (mux - ADS1220_MUX_AIN0_AVSS)];
	} else if (mux == ADS1220_MUX_REF_MONITOR) {
		/* The monitors bypass the PGA and convert with the internal reference */
		vin = vref / 4;
		gain = 1;
		vref = ADS1220_REF_INTERNAL_UV;
	} else if (mux == ADS1220_MUX_SUPPLY_MONITOR) {
		vin = in[ADS1220_EMUL_AVDD] / 4;
		gain = 1;
		vref = ADS1220_REF_INTERNAL_UV;
	} else {
		vin = 0;
		gain = 1;
	}

	if (vref <= 0) {
		data->result = 0;

		return;
	}

	code = (vin * gain * full_scale) / vref;
	data->result = (int32_t)CLAMP(code, -full_scale, full_scale - 1);
}

/**
 * @brief Queue the response of a command.
 *
 * @param xfer Transfer state.
 * @param buf  Response.
 * @param len  Length of the response.
 */
static void ads1220_emul_respond(struct ads1220_emul_xfer *xfer, const uint8_t *buf, uint8_t len)
{
	memcpy(xfer->out, buf, len);
	xfer->out_len = len;
	xfer->out_pos = 0;
	xfer->skip = len;
}

/**
 * @brief Decode a byte on DIN.
 *
 * @param target Emulator of the device.
 * @param xfer   Transfer state.
 * @param din    Byte on DIN.
 */
static void ads1220_emul_decode(const struct emul *target, struct ads1220_emul_xfer *xfer,
				uint8_t din)
{
	const struct ads1220_emul_cfg *cfg = target->cfg;
	struct ads1220_emul_data *data = target->data;
	uint8_t buf[ADS1220_EMUL_OUT_MAX];
	uint8_t reg = (din >> 2) & 0x3U;
	uint8_t num = (din & 0x3U) + 1U;
	uint32_t result;

	if (xfer->wreg_left > 0) {
		data->reg[xfer->wreg_reg] = din;
		xfer->wreg_reg++;
		xfer->wreg_left--;

		return;
	}

	if (xfer->skip > 0) {
		xfer->skip--;

		return;
	}

	if ((din & ADS1220_CMD_RREG_WREG_MASK) == ADS1220_CMD_WREG(0U, 1U)) {
		xfer->wreg_reg = reg;
		xfer->wreg_left = MIN(num, ADS1220_REG_COUNT - reg);
	} else if ((din & ADS1220_CMD_RREG_WREG_MASK) == ADS1220_CMD_RREG(0U, 1U)) {
		num = MIN(num, ADS1220_REG_COUNT - reg);
		memcpy(buf, &data->reg[reg], num);
		if (data->corrupt_readbacks > 0) {
			data->corrupt_readbacks--;
			buf[0] ^= BIT(0);
		}

		ads1220_emul_respond(xfer, buf, num);
	} else if ((din & ADS1220_CMD_RDATA_MASK) == ADS1220_CMD_RDATA) {
		result = (uint32_t)data->result;
		if ((xfer->corrupt == true) && (xfer->rdata < data->corrupt_copies)) {
			result ^= BIT(xfer->rdata);
		}

		xfer->rdata++;
		if (cfg->resolution == 16) {
			sys_put_be16((uint16_t)result, buf);
		} else {
			sys_put_be24(result, buf);
		}

		ads1220_emul_respond(xfer, buf, cfg->resolution / 8);
	} else if ((din & ~BIT(0)) == ADS1220_CMD_RESET) {
		data->resets++;
		memset(data->reg, 0, sizeof(data->reg));
		data->result = 0;
	} else if ((din & ~BIT(0)) == ADS1220_CMD_START) {
		data->starts++;
		ads1220_emul_convert(target);
	} else {
		/* The device ignores unknown commands */
	}
}

/**
 * @brief SPI emulator API, one transfer with chip select active.
 *
 * @param target  Emulator of the device.
 * @param config  SPI configuration.
 * @param tx_bufs Bytes on DIN, NULL for 0x00.
 * @param rx_bufs Bytes on DOUT, may be NULL.
 *
 * @retval 0 on success.
 * @retval -EINVAL if the SPI mode is not mode 1.
 */
static int ads1220_emul_io(const struct emul *target, const struct spi_config *config,
			   const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	struct ads1220_emul_data *data = target->data;
	struct ads1220_emul_xfer xfer = {0};
	size_t len = MAX(ads1220_emul_len(tx_bufs), ads1220_emul_len(rx_bufs));
	uint8_t *din;
	uint8_t *dout;

	if ((config->operation & (SPI_MODE_CPOL | SPI_MODE_CPHA)) != SPI_MODE_CPHA) {
		LOG_ERR("SPI mode 1 required");

		return -EINVAL;
	}

	if (data->corrupt_reads > 0) {
		xfer.corrupt = true;
	}

	for (size_t i = 0; i < len; i++) {
		dout = ads1220_emul_byte(rx_bufs, i);
		din = ads1220_emul_byte(tx_bufs, i);

		if (dout != NULL) {
			*dout = 0xFFU;
			if (xfer.out_pos < xfer.out_len) {
				*dout = xfer.out[xfer.out_pos];
			}
		}

		if (xfer.out_pos < xfer.out_len) {
			xfer.out_pos++;
		}

		if (din == NULL) {
			ads1220_emul_decode(target, &xfer, 0x00U);
		} else {
			ads1220_emul_decode(target, &xfer, *din);
		}
	}

	if ((xfer.corrupt == true) && (xfer.rdata > 0)) {
		data->corrupt_reads--;
	}

	return 0;
}

void ads1220_emul_set_input(const struct emul *target, enum ads1220_emul_input input,
			    int32_t microvolt)
{
	struct ads1220_emul_data *data = target->data;

	if (input < ADS1220_EMUL_INPUT_COUNT) {
		data->input_uv[input] = microvolt;
	}
}

uint8_t ads1220_emul_get_reg(const struct emul *target, uint8_t reg)
{
	struct ads1220_emul_data *data = target->data;

	if (reg >= ADS1220_REG_COUNT) {
		return 0;
	}

	return data->reg[reg];
}

uint32_t ads1220_emul_get_resets(const struct emul *target)
{
	struct ads1220_emul_data *data = target->data;

	return data->resets;
}

uint32_t ads1220_emul_get_starts(const struct emul *target)
{
	struct ads1220_emul_data *data = target->data;

	return data->starts;
}

void ads1220_emul_corrupt_readback(const struct emul *target, uint8_t count)
{
	struct ads1220_emul_data *data = target->data;

	data->corrupt_readbacks = count;
}

void ads1220_emul_corrupt_read(const struct emul *target, uint8_t count, uint8_t copies)
{
	struct ads1220_emul_data *data = target->data;

	data->corrupt_reads = count;
	data->corrupt_copies = copies;
}

/**
 * @brief Initialize the emulator: registers 0, AVDD 3.3 V, other inputs 0 V.
 *
 * @param target Emulator of the device.
 * @param parent SPI emulator controller.
 *
 * @retval 0 always.
 */
static int ads1220_emul_init(const struct emul *target, const struct device *parent)
{
	struct ads1220_emul_data *data = target->data;

	ARG_UNUSED(parent);

	memset(data, 0, sizeof(*data));
	data->input_uv[ADS1220_EMUL_AVDD] = ADS1220_EMUL_AVDD_UV;

	return 0;
}

static struct spi_emul_api ads1220_emul_api = {
	.io = ads1220_emul_io,
};

#define ADS1220_EMUL(n, t, res)                                                                    \
	static const struct ads1220_emul_cfg t##_emul_cfg_##n = {.resolution = res};               \
	static struct ads1220_emul_data t##_emul_data_##n;                                         \
	EMUL_DT_INST_DEFINE(n, ads1220_emul_init, &t##_emul_data_##n, &t##_emul_cfg_##n,           \
			    &ads1220_emul_api, NULL);

#define DT_DRV_COMPAT ti_ads1220
DT_INST_FOREACH_STATUS_OKAY_VARGS(ADS1220_EMUL, ads1220, 24)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_ads1120
DT_INST_FOREACH_STATUS_OKAY_VARGS(ADS1220_EMUL, ads1120, 16)
