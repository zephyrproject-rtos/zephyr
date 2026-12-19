/*
 * Copyright (c) 2026 Enbo Fan
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/spi_emul.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "mt6835.h"
#include "mt6835_emul.h"

#define MT6835_EMUL_NUM_REGS 0x020U

/* Non-zero sentinel reserved bits to verify driver Read-Modify-Write safety */
#define MT6835_EMUL_REG_00A_RESERVED 0x05U
#define MT6835_EMUL_REG_00D_RESERVED 0xA0U
#define MT6835_EMUL_REG_011_RESERVED 0x80U
#define MT6835_EMUL_DEFAULT_BW       0x05U

struct mt6835_emul_cfg {
	uint8_t res_bits;
	uint8_t angle_shift;
	uint8_t default_hyst;
};

struct mt6835_emul_data {
	uint8_t reg[MT6835_EMUL_NUM_REGS];
	uint32_t raw_angle;
	uint8_t status;
	uint8_t crc_xor_mask;
};

void mt6835_emul_reset(const struct emul *target)
{
	const struct mt6835_emul_cfg *cfg = target->cfg;
	struct mt6835_emul_data *data = target->data;

	memset(data, 0, sizeof(*data));
	data->reg[MT6835_REG_ZERO_POS_LSB] = MT6835_EMUL_REG_00A_RESERVED;
	data->reg[MT6835_REG_ROT_HYST] = MT6835_EMUL_REG_00D_RESERVED | cfg->default_hyst;
	data->reg[MT6835_REG_BW] = MT6835_EMUL_REG_011_RESERVED | MT6835_EMUL_DEFAULT_BW;
}

void mt6835_emul_set_angle(const struct emul *target, uint32_t raw_angle)
{
	const struct mt6835_emul_cfg *cfg = target->cfg;
	struct mt6835_emul_data *data = target->data;

	data->raw_angle = raw_angle & GENMASK(cfg->res_bits - 1U, 0);
}

void mt6835_emul_set_status(const struct emul *target, uint8_t status)
{
	struct mt6835_emul_data *data = target->data;

	data->status = status & MT6835_STATUS_MASK;
}

void mt6835_emul_set_crc_corrupt(const struct emul *target, uint8_t xor_mask)
{
	struct mt6835_emul_data *data = target->data;

	data->crc_xor_mask = xor_mask;
}

uint8_t mt6835_emul_get_reg(const struct emul *target, uint16_t addr)
{
	const struct mt6835_emul_data *data = target->data;

	if (addr >= MT6835_EMUL_NUM_REGS) {
		return 0U;
	}

	return data->reg[addr];
}

static int mt6835_emul_io_spi(const struct emul *target, const struct spi_config *config,
			      const struct spi_buf_set *tx_bufs, const struct spi_buf_set *rx_bufs)
{
	const struct mt6835_emul_cfg *cfg = target->cfg;
	struct mt6835_emul_data *data = target->data;
	const uint8_t *tx;
	uint8_t *rx;
	size_t tx_len;
	uint16_t header;
	uint8_t cmd;
	uint16_t addr;

	ARG_UNUSED(config);

	if ((tx_bufs == NULL) || (tx_bufs->count < 1U) || (tx_bufs->buffers[0].buf == NULL)) {
		return -EIO;
	}

	tx = tx_bufs->buffers[0].buf;
	tx_len = tx_bufs->buffers[0].len;
	if (tx_len < MT6835_REG_FRAME_LEN) {
		return -EIO;
	}

	header = sys_get_be16(tx);
	cmd = FIELD_GET(MT6835_CMD_MASK, header);
	addr = FIELD_GET(MT6835_ADDR_MASK, header);

	switch (cmd) {
	case MT6835_CMD_READ:
		if ((rx_bufs == NULL) || (rx_bufs->count < 1U) ||
		    (rx_bufs->buffers[0].buf == NULL) ||
		    (rx_bufs->buffers[0].len < MT6835_REG_FRAME_LEN) ||
		    (addr >= MT6835_EMUL_NUM_REGS)) {
			return -EIO;
		}
		rx = rx_bufs->buffers[0].buf;
		rx[2] = data->reg[addr];
		return 0;

	case MT6835_CMD_WRITE:
		if (addr >= MT6835_EMUL_NUM_REGS) {
			return -EIO;
		}
		data->reg[addr] = tx[2];
		return 0;

	case MT6835_CMD_BURST_READ:
		if ((addr != MT6835_REG_ANGLE_MSB) || (tx_len < MT6835_BURST_FRAME_LEN) ||
		    (rx_bufs == NULL) || (rx_bufs->count < 1U) ||
		    (rx_bufs->buffers[0].buf == NULL) ||
		    (rx_bufs->buffers[0].len < MT6835_BURST_FRAME_LEN)) {
			return -EIO;
		}
		rx = rx_bufs->buffers[0].buf;
		sys_put_be24((data->raw_angle << cfg->angle_shift) | data->status, &rx[2]);
		rx[5] = crc8(&rx[2], MT6835_BURST_DATA_LEN, MT6835_CRC8_POLY, MT6835_CRC8_INIT,
			     false) ^
			data->crc_xor_mask;
		return 0;

	default:
		return -EIO;
	}
}

static int mt6835_emul_init(const struct emul *target, const struct device *parent)
{
	ARG_UNUSED(parent);

	mt6835_emul_reset(target);
	return 0;
}

static const struct spi_emul_api mt6835_emul_api_spi = {
	.io = mt6835_emul_io_spi,
};

static const struct mt6835_emul_cfg mt6835_emul_chip_cfg __maybe_unused = {
	.res_bits = 21U,
	.angle_shift = 3U,
	.default_hyst = 0x07U,
};

static const struct mt6835_emul_cfg mt6826s_emul_chip_cfg __maybe_unused = {
	.res_bits = 15U,
	.angle_shift = 9U,
	.default_hyst = 0x01U,
};

#define MT6835_EMUL_DEFINE(inst, partno, cfg_ptr)                                                  \
	static struct mt6835_emul_data mt6835_emul_data_##partno##_##inst;                         \
	EMUL_DT_INST_DEFINE(inst, mt6835_emul_init, &mt6835_emul_data_##partno##_##inst,           \
			    (cfg_ptr), &mt6835_emul_api_spi, NULL)

#define DT_DRV_COMPAT magntek_mt6835
DT_INST_FOREACH_STATUS_OKAY_VARGS(MT6835_EMUL_DEFINE, mt6835, &mt6835_emul_chip_cfg)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT magntek_mt6826s
DT_INST_FOREACH_STATUS_OKAY_VARGS(MT6835_EMUL_DEFINE, mt6826s, &mt6826s_emul_chip_cfg)
