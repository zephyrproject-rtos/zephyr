/*
 * Copyright 2026 Alif Semiconductor
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sdhc_emul_core.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>

LOG_MODULE_REGISTER(sdhc_emul_core, CONFIG_SDHC_LOG_LEVEL);

void sdhc_emul_core_build_cid(struct sdhc_emul_card *card, int ordinal)
{
	card->cid[0] = 0x01;
	card->cid[1] = 'Z';
	card->cid[2] = 'E';
	card->cid[3] = 'Z';
	card->cid[4] = 'E';
	card->cid[5] = 'M';
	card->cid[6] = 'U';
	card->cid[7] = 'L';
	card->cid[9] = (ordinal >> 24) & 0xFF;
	card->cid[10] = (ordinal >> 16) & 0xFF;
	card->cid[11] = (ordinal >> 8) & 0xFF;
	card->cid[12] = ordinal & 0xFF;
}

void sdhc_emul_core_build_csd(struct sdhc_emul_card *card)
{
	uint32_t c_size;

	memset(card->csd, 0, sizeof(card->csd));

	if (card->type == SDHC_EMUL_TYPE_SDHC || card->type == SDHC_EMUL_TYPE_SDXC) {
		card->csd[0] = 0x40;
		card->csd[5] = 9;
		c_size = (card->n_blocks / 1024) - 1;
		card->csd[7] = (c_size >> 16) & 0x3F;
		card->csd[8] = (c_size >> 8) & 0xFF;
		card->csd[9] = c_size & 0xFF;
	} else if (card->type == SDHC_EMUL_TYPE_EMMC) {
		card->csd[0] = 0xD0;
		card->csd[5] = 9;
	} else {
		/* SDIO cards do not use a standard CSD; already zeroed above */
	}
}

void sdhc_emul_core_build_ext_csd(struct sdhc_emul_card *card)
{
	memset(card->ext_csd, 0, sizeof(card->ext_csd));
	card->ext_csd[MMC_EXT_CSD_SEC_COUNT + 0] = card->n_blocks & 0xFF;
	card->ext_csd[MMC_EXT_CSD_SEC_COUNT + 1] = (card->n_blocks >> 8) & 0xFF;
	card->ext_csd[MMC_EXT_CSD_SEC_COUNT + 2] = (card->n_blocks >> 16) & 0xFF;
	card->ext_csd[MMC_EXT_CSD_SEC_COUNT + 3] = (card->n_blocks >> 24) & 0xFF;
	card->ext_csd[MMC_EXT_CSD_REV] = MMC_5_1;
	card->ext_csd[MMC_EXT_CSD_STRUCTURE] = 2;
	card->ext_csd[MMC_EXT_CSD_CARD_TYPE] = (1 << 0) | (1 << 1) | (1 << 4) | (1 << 5);
}

void sdhc_emul_core_init_sdio_regs(struct sdhc_emul_card *card)
{
	memset(card->cccr, 0, sizeof(card->cccr));
	memset(card->fbr, 0, sizeof(card->fbr));

	card->cccr[0x00] = 0x32;
	card->cccr[SDIO_CCCR_SD] = 0x02;

	/* CIS address, little endian: the chain starts at cccr[0x80] */
	card->cccr[SDIO_CCCR_CIS + 0] = 0x80;
	card->cccr[SDIO_CCCR_CIS + 1] = 0x00;
	card->cccr[SDIO_CCCR_CIS + 2] = 0x00;

	card->cccr[0x80] = SDIO_TPL_CODE_FUNCE; /* tuple code */
	card->cccr[0x81] = 4;                  /* body length */
	card->cccr[0x82] = 0x00;               /* body[0], extended type */
	card->cccr[0x83] = 0x00;               /* body[1], max block size low */
	card->cccr[0x84] = 0x02;               /* body[2], max block size high = 512 */
	card->cccr[0x85] = 0x32;               /* body[3], max transfer speed */
	card->cccr[0x86] = SDIO_TPL_CODE_END;

	for (uint8_t fn = 1; fn <= card->sdio_fn_count && fn < ARRAY_SIZE(card->fbr); fn++) {
		card->fbr[fn][0x00] = 0x01;
		card->fbr[fn][SDIO_FBR_CIS + 0] = 0x80;
		card->fbr[fn][SDIO_FBR_CIS + 1] = 0x00;
		card->fbr[fn][SDIO_FBR_CIS + 2] = 0x00;
	}
}

uint8_t *sdhc_emul_core_block_ptr(struct sdhc_emul_card *card, uint32_t block_num)
{
	if (block_num >= card->n_blocks) {
		return NULL;
	}
	return card->storage + (block_num * card->block_size);
}

int sdhc_emul_core_validate_data(struct sdhc_emul_card *card, struct sdhc_data *data)
{
	size_t total_size;

	if (data == NULL || data->data == NULL || data->blocks == 0) {
		return -EINVAL;
	}
	if (data->block_size != 0 && data->block_size != card->block_size) {
		return -EINVAL;
	}
	if (data->block_addr >= card->n_blocks ||
	    data->blocks > card->n_blocks - data->block_addr) {
		return -EINVAL;
	}
	if (size_mul_overflow((size_t)data->blocks, (size_t)card->block_size, &total_size)) {
		return -EOVERFLOW;
	}
	return 0;
}

int sdhc_emul_core_xfer_size(struct sdhc_emul_card *card, struct sdhc_data *data,
			     size_t *total_size)
{
	int ret = sdhc_emul_core_validate_data(card, data);

	if (ret != 0) {
		return ret;
	}
	(void)size_mul_overflow((size_t)data->blocks, (size_t)card->block_size, total_size);
	return 0;
}

/* R1 with the card's current state and no error flags. */
static void sdhc_emul_set_r1(struct sdhc_emul_card *card, struct sdhc_command *cmd)
{
	cmd->response[0] = (card->state << SD_R1_CURRENT_STATE_OFFSET) | SD_R1_RDY_DATA;
}

static void sdhc_emul_cmd0(struct sdhc_emul_card *card)
{
	card->state = SDHC_STATE_IDLE;
	card->rca = 0;
	card->bus_width = 1;
	card->hs200_mode = false;
	card->hs400_mode = false;
	card->next_is_acmd = false;
	card->multi_block_count = 0;
	card->ext_csd[MMC_EXT_CSD_BUS_WIDTH] = 0;
	card->ext_csd[MMC_EXT_CSD_HS_TIMING] = 0;
}

static int sdhc_emul_cmd_app(struct sdhc_emul_card *card, struct sdhc_command *cmd,
		       struct sdhc_data *data)
{
	if (cmd->opcode == SD_APP_SET_BUS_WIDTH) {
		card->bus_width = (cmd->arg & 0x02) ? 4 : 1;
		sdhc_emul_set_r1(card, cmd);
		return 0;
	}
	if (cmd->opcode == SD_APP_SEND_OP_COND) {

		uint32_t ocr;

		if (card->type != SDHC_EMUL_TYPE_SD &&
			card->type != SDHC_EMUL_TYPE_SDHC &&
			card->type != SDHC_EMUL_TYPE_SDXC) {
			return -ENOTSUP;
		}

		ocr = card->ocr & ~SD_OCR_CARD_CAP_FLAG;

		if (card->type == SDHC_EMUL_TYPE_SDHC ||
			card->type == SDHC_EMUL_TYPE_SDXC) {
			ocr |= SD_OCR_CARD_CAP_FLAG;
		}

		cmd->response[0] = ocr | SD_OCR_PWR_BUSY_FLAG;
		card->state = SDHC_STATE_READY;
		return 0;
	}
	if (cmd->opcode == SD_APP_SEND_NUM_WRITTEN_BLK) {
		if (!data || !data->data) {
			return -EINVAL;
		}
		/* A failed write programmed no blocks. */
		memset(data->data, 0, 4);
		data->bytes_xfered = 4;
		sdhc_emul_set_r1(card, cmd);
		return 0;
	}
	if (cmd->opcode == SD_APP_SEND_SCR) {
		if (!data || !data->data) {
			return -EINVAL;
		}
		uint8_t *scr = (uint8_t *)data->data;

		memset(scr, 0, 8);
		scr[0] = 0x02;
		scr[1] = 0x25;
		cmd->response[0] = (card->state << SD_R1_CURRENT_STATE_OFFSET);
		data->bytes_xfered = 8;
		return 0;
	}
	return -ENOTSUP;
}

static int sdhc_emul_cmd_sdio_op_cond(struct sdhc_emul_card *card,
				    struct sdhc_command *cmd)
{
	if (card->type == SDHC_EMUL_TYPE_SDIO) {
		cmd->response[0] = (card->sdio_fn_count << SDIO_OCR_IO_NUMBER_SHIFT) |
				   (card->ocr & SDIO_IO_OCR_MASK) |
				   SDIO_OCR_IO_READY_FLAG;
		return 0;
	}
	if (card->type == SDHC_EMUL_TYPE_EMMC) {
		if (cmd->arg & BIT(15)) {
			card->state = SDHC_STATE_SLEEP;
		} else {
			card->state = SDHC_STATE_STANDBY;
		}
		return 0;
	}
	return -ENOTSUP;
}

static int sdhc_emul_cmd_switch(struct sdhc_emul_card *card,
			    struct sdhc_command *cmd,
				struct sdhc_data *data)
{
	if (card->type != SDHC_EMUL_TYPE_EMMC) {
		uint8_t *status;

		if (data == NULL || data->data == NULL || data->blocks == 0U ||
		    data->block_size < 64U) {
			return -EINVAL;
		}
		status = data->data;
		memset(status, 0, 64);
		/* Group 1: function 0 (default) and function 1 (high speed) */
		status[13] = BIT(0) | HIGH_SPEED_BUS_SPEED;
		/* Selected group-1 function is echoed in the low nibble */
		status[16] = (cmd->arg & 0xFU) <= SD_TIMING_HIGH_SPEED ?
			     (cmd->arg & 0xFU) : 0xFU;
		data->bytes_xfered = 64;

		return 0;
	}

	uint8_t access = (cmd->arg >> 24) & 0x3;
	uint8_t index = (cmd->arg >> 16) & 0xFF;
	uint8_t value = (cmd->arg >> 8) & 0xFF;

	if (access != 3) {
		return 0;
	}
	if (index == MMC_EXT_CSD_HS_TIMING &&
		value == MMC_HS400_TIMING && !card->hs200_mode) {
		return -EINVAL;
	}
	card->ext_csd[index] = value;
	if (index == MMC_EXT_CSD_HS_TIMING) {
		if (value == MMC_HS200_TIMING) {
			card->hs200_mode = true;
		}
		if (value == MMC_HS400_TIMING) {
			card->hs400_mode = true;
		}
	}
	return 0;
}

static int sdhc_emul_cmd_select_card(struct sdhc_emul_card *card)
{
	if (card->state == SDHC_STATE_STANDBY) {
		card->state = SDHC_STATE_TRANSFER;
	} else if (card->state == SDHC_STATE_TRANSFER) {
		card->state = SDHC_STATE_STANDBY;
	}
	return 0;
}

static int sdhc_emul_cmd_if_cond(struct sdhc_emul_card *card,
				  struct sdhc_command *cmd,
				  struct sdhc_data *data)
{
	uint8_t resp_idx = card->is_spi ? 1 : 0;

	if (card->type == SDHC_EMUL_TYPE_EMMC) {
		if (data && data->data) {
			memcpy(data->data, card->ext_csd, 512);
			data->bytes_xfered = 512;
		}
		return 0;
	}

	if ((cmd->arg & SD_IF_COND_VHS_MASK) != SD_IF_COND_VHS_3V3) {
		if (card->is_spi) {
			/* SPI mode responds with VCA of 0 and the check pattern (Table 7-5) */
			cmd->response[resp_idx] = cmd->arg & 0xFFU;
			return 0;
		}
		/* SD mode does not respond */
		return -ETIMEDOUT;
	}

	cmd->response[resp_idx] = (cmd->arg & 0xFFF00) | (cmd->arg & 0xFF);
	return 0;
}

/*
 * In SPI mode the CID and CSD are read as a 16 byte data block, MSB first
 * (section 7.2.6). cxd holds the register in SD mode response word order.
 */
static int sdhc_emul_spi_send_cxd(const uint32_t cxd[4], struct sdhc_data *data)
{
	uint8_t *buf;

	if (data == NULL || data->data == NULL || data->blocks == 0U ||
	    data->block_size < 16U) {
		return -EINVAL;
	}

	buf = data->data;
	for (size_t i = 0; i < 4U; i++) {
		sys_put_be32(cxd[3U - i], &buf[i * 4U]);
	}
	data->bytes_xfered = 16U;

	return 0;
}

static int sdhc_emul_cmd_send_csd(struct sdhc_emul_card *card,
				  struct sdhc_command *cmd,
				  struct sdhc_data *data)
{
	if (card->type == SDHC_EMUL_TYPE_SDHC || card->type == SDHC_EMUL_TYPE_SDXC) {
		uint32_t c_size = (card->n_blocks >= 1024) ?
				  (card->n_blocks / 1024) - 1 : 0;

		memset(cmd->response, 0, sizeof(cmd->response));
		cmd->response[3] = 0x40000000; /* CSD structure 1 */
		cmd->response[2] = (c_size >> 16) & 0x3F;
		cmd->response[1] = (c_size & 0xFFFF) << 16;
	} else if (card->type == SDHC_EMUL_TYPE_SD) {
		uint32_t shift = 2;
		uint32_t c_size;
		uint8_t c_size_mult;

		/* CSD structure 0: blocks = (C_SIZE+1) << (C_SIZE_MULT+2)
		 * with READ_BL_LEN = 9 (512-byte blocks).
		 */
		if (card->n_blocks == 0) {
			return -EINVAL;
		}
		while (shift < 9U && (card->n_blocks >> shift) > 4096U) {
			shift++;
		}
		c_size_mult = (uint8_t)(shift - 2U);
		c_size = (card->n_blocks >> shift) - 1U;

		memset(cmd->response, 0, sizeof(cmd->response));
		/* structure 0, TRAN_SPEED 0x32 (25 MHz) */
		cmd->response[3] = 0x00000032U;
		/* CCC (partial) + READ_BL_LEN=9 + C_SIZE[11:2] */
		cmd->response[2] = (0x5B5U << 20) | (9U << 16) | ((c_size >> 2) & 0x3FFU);
		/* C_SIZE[1:0] + C_SIZE_MULT + ERASE_BLK_EN */
		cmd->response[1] = ((c_size & 0x3U) << 30) |
				   ((uint32_t)c_size_mult << 15) |
				   BIT(14);
		/* WRITE_BL_LEN = 9 */
		cmd->response[0] = (9U << 22);
	} else if (card->type == SDHC_EMUL_TYPE_EMMC) {
		memset(cmd->response, 0, sizeof(cmd->response));
		cmd->response[3] = 0xD0000000;
	} else {
		/* SDIO: no CSD */
		memset(cmd->response, 0, sizeof(cmd->response));
	}

	if (card->is_spi) {
		return sdhc_emul_spi_send_cxd(cmd->response, data);
	}

	return 0;
}

static int sdhc_emul_cmd_send_cid(struct sdhc_emul_card *card, struct sdhc_command *cmd,
				  struct sdhc_data *data)
{
	uint32_t cid[4];

	memcpy(cid, card->cid, sizeof(cid));

	if (card->is_spi) {
		return sdhc_emul_spi_send_cxd(cid, data);
	}

	memcpy(cmd->response, cid, sizeof(cid));
	return 0;
}

static int sdhc_emul_cmd_read_block(struct sdhc_emul_card *card,
				struct sdhc_data *data)
{
	size_t total_size;
	uint8_t *ptr;

	if ((!card->is_spi) && (card->state != SDHC_STATE_TRANSFER)) {
		return -EINVAL;
	}
	if (sdhc_emul_core_xfer_size(card, data, &total_size) != 0) {
		return -EINVAL;
	}
	ptr = sdhc_emul_core_block_ptr(card, data->block_addr);
	if (!ptr) {
		return -EINVAL;
	}
	memcpy(data->data, ptr, total_size);
	data->bytes_xfered = total_size;
	return 0;
}

static int sdhc_emul_cmd_write_block(struct sdhc_emul_card *card,
				 struct sdhc_data *data)
{
	size_t total_size;
	uint8_t *ptr;

	if ((!card->is_spi) && (card->state != SDHC_STATE_TRANSFER)) {
		return -EINVAL;
	}
	if (sdhc_emul_core_xfer_size(card, data, &total_size) != 0) {
		return -EINVAL;
	}
	ptr = sdhc_emul_core_block_ptr(card, data->block_addr);
	if (!ptr) {
		return -EINVAL;
	}
	memcpy(ptr, data->data, total_size);
	data->bytes_xfered = total_size;
	return 0;
}

static int sdhc_emul_cmd_erase(struct sdhc_emul_card *card)
{
	if (card->erase_start > card->erase_end ||
	    card->erase_start >= card->n_blocks ||
	    card->erase_end >= card->n_blocks) {
		return -EINVAL;
	}
	for (uint32_t i = card->erase_start; i <= card->erase_end; i++) {
		uint8_t *blk = sdhc_emul_core_block_ptr(card, i);

		memset(blk, 0, card->block_size);
	}
	return 0;
}

static int sdhc_emul_cmd_sdio_direct(struct sdhc_emul_card *card,
				 struct sdhc_command *cmd)
{
	if (card->type != SDHC_EMUL_TYPE_SDIO) {
		return -ENOTSUP;
	}

	bool write = (cmd->arg >> 31) & 0x1;
	bool read_after_write = (cmd->arg >> 27) & 0x1;
	uint8_t func = (cmd->arg >> 28) & 0x7;
	uint32_t addr = (cmd->arg >> 9) & 0x1FFFF;
	uint8_t write_data = cmd->arg & 0xFF;
	uint8_t read_data;

	if (func > card->sdio_fn_count) {
		return -EINVAL;
	}
	if (func == 0) {
		if (addr < 0x100U) {
			if (write) {
				card->cccr[addr] = write_data;
			}
			read_data = card->cccr[addr];
		} else if (addr < 0x800U) {
			uint8_t fbr_fn = addr / 0x100U;
			uint32_t off = addr - SDIO_FBR_BASE(fbr_fn);

			if (fbr_fn > card->sdio_fn_count) {
				return -EINVAL;
			}
			if (write) {
				card->fbr[fbr_fn][off] = write_data;
			}
			read_data = card->fbr[fbr_fn][off];
		} else {
			return -EINVAL;
		}
	} else {
		if (addr >= sizeof(card->sdio_fn_buf[func])) {
			return -EINVAL;
		}
		if (write) {
			card->sdio_fn_buf[func][addr] = write_data;
		}
		read_data = card->sdio_fn_buf[func][addr];
	}
	cmd->response[0] = (1 << 12) |
			   ((write && !read_after_write) ? write_data : read_data);
	return 0;
}

static uint8_t *sdhc_emul_sdio_fn0_reg(struct sdhc_emul_card *card, uint32_t addr)
{
	if (addr < 0x100U) {
		return &card->cccr[addr];
	}

	return &card->fbr[addr / 0x100U][addr % 0x100U];
}

static int sdhc_emul_cmd_sdio_extended(struct sdhc_emul_card *card,
				   struct sdhc_command *cmd,
				   struct sdhc_data *data)
{
	if (card->type != SDHC_EMUL_TYPE_SDIO) {
		return -ENOTSUP;
	}
	if (data == NULL || data->data == NULL) {
		return -EINVAL;
	}

	bool write = (cmd->arg >> 31) & 0x1;
	uint8_t func = (cmd->arg >> 28) & 0x7;
	bool block_mode = (cmd->arg >> 27) & 0x1;
	uint32_t addr = (cmd->arg >> 9) & 0x1FFFF;
	uint32_t count = cmd->arg & 0x1FF;
	size_t len;

	if (func > card->sdio_fn_count) {
		return -EINVAL;
	}
	if (data->block_size == 0U || data->blocks == 0U) {
		return -EINVAL;
	}

	if (block_mode) {
		if (count == 0U || data->block_size == 0U) {
			return -EINVAL;
		}
		len = count * data->block_size;
	} else if (count == 0) {
		len = 512;
	} else {
		len = count;
	}

	if (len > (size_t)data->blocks * data->block_size) {
		return -EINVAL;
	}

	if (func == 0U) {
		uint8_t *buf = data->data;

		const uint32_t cia_end = SDIO_FBR_BASE(SDIO_MAX_IO_NUMS + 1);

		if (len == 0U || addr >= cia_end || len > cia_end - addr) {
			return -EINVAL;
		}
		if (addr + len > SDIO_FBR_BASE(1) &&
			((addr + len - 1U) / SDIO_FBR_BASE(1)) > card->sdio_fn_count) {
			return -EINVAL;
		}
		for (size_t i = 0; i < len; i++) {
			uint8_t *reg = sdhc_emul_sdio_fn0_reg(card, addr + i);

			if (write) {
				*reg = buf[i];
			} else {
				buf[i] = *reg;
			}
		}
	} else {
		if (addr >= sizeof(card->sdio_fn_buf[func]) ||
			len > sizeof(card->sdio_fn_buf[func]) - addr) {
			return -EINVAL;
		}
		if (write) {
			memcpy(&card->sdio_fn_buf[func][addr], data->data, len);
		} else {
			memcpy(data->data, &card->sdio_fn_buf[func][addr], len);
		}
	}

	data->bytes_xfered = len;
	cmd->response[0] = (1 << 12);

	return 0;
}

static int sdhc_emul_cmd_set_block_size(struct sdhc_emul_card *card,
					struct sdhc_command *cmd)
{
	if (cmd->arg != 512) {
		return -EINVAL;
	}
	card->block_size = cmd->arg;
	return 0;
}

static int sdhc_emul_cmd_tuning_block(struct sdhc_data *data)
{
	if (data && data->data) {
		memset(data->data, 0xA5, 128);
		data->bytes_xfered = 128;
	}
	return 0;
}

static int sdhc_emul_cmd_spi_read_ocr(struct sdhc_emul_card *card,
				      struct sdhc_command *cmd)
{
	uint32_t ocr = card->ocr & ~(SD_OCR_PWR_BUSY_FLAG | SD_OCR_CARD_CAP_FLAG);

	if (!card->is_spi) {
		return -ENOTSUP;
	}

	/* Busy is set once initialization is complete, CCS is valid only then (section 5.1) */
	if (card->state != SDHC_STATE_IDLE) {
		ocr |= SD_OCR_PWR_BUSY_FLAG;
		if (card->type == SDHC_EMUL_TYPE_SDHC ||
			card->type == SDHC_EMUL_TYPE_SDXC) {
			ocr |= SD_OCR_CARD_CAP_FLAG;
		}
	}
	cmd->response[1] = ocr;
	return 0;
}

static int sdhc_emul_cmd_std(struct sdhc_emul_card *card, struct sdhc_command *cmd,
			     struct sdhc_data *data)
{
	int ret = 0;

	switch (cmd->opcode) {
	case SD_GO_IDLE_STATE:
		sdhc_emul_cmd0(card);
		break;
	case MMC_SEND_OP_COND:
		if (card->type != SDHC_EMUL_TYPE_EMMC) {
			ret = -ENOTSUP;
			break;
		}
		cmd->response[0] = card->ocr | MMC_OCR_SECTOR_MODE | MMC_OCR_PWR_BUSY_FLAG;
		card->state = SDHC_STATE_READY;
		break;
	case SD_ALL_SEND_CID:
		memcpy(cmd->response, card->cid, 16);
		card->state = SDHC_STATE_IDENT;
		break;
	case SD_SEND_CID:
		ret = sdhc_emul_cmd_send_cid(card, cmd, data);
		break;
	case SD_SEND_RELATIVE_ADDR:
		if (card->type == SDHC_EMUL_TYPE_EMMC) {
			sdhc_emul_set_r1(card, cmd);
			card->state = SDHC_STATE_STANDBY;
			break;
		}
		card->rca = 0x1234;
		cmd->response[0] = (card->rca << SD_R6_RCA_OFFSET) |
				 (card->state << SD_R1_CURRENT_STATE_OFFSET);
		card->state = SDHC_STATE_STANDBY;
		break;
	case SDIO_SEND_OP_COND:
		ret = sdhc_emul_cmd_sdio_op_cond(card, cmd);
		break;
	case SD_SWITCH:
		ret = sdhc_emul_cmd_switch(card, cmd, data);
		if (ret == 0) {
			sdhc_emul_set_r1(card, cmd);
		}
		break;
	case SD_SELECT_CARD:
		ret = sdhc_emul_cmd_select_card(card);
		if (ret == 0) {
			sdhc_emul_set_r1(card, cmd);
		}
		break;
	case SD_SEND_IF_COND:
		ret = sdhc_emul_cmd_if_cond(card, cmd, data);
		break;
	case SD_SEND_CSD:
		ret = sdhc_emul_cmd_send_csd(card, cmd, data);
		break;
	case SD_STOP_TRANSMISSION:
		card->state = SDHC_STATE_TRANSFER;
		break;
	case SD_SEND_STATUS:
		sdhc_emul_set_r1(card, cmd);
		break;
	case SD_SET_BLOCK_SIZE:
		ret = sdhc_emul_cmd_set_block_size(card, cmd);
		if (ret == 0) {
			sdhc_emul_set_r1(card, cmd);
		}
		break;
	case SD_READ_SINGLE_BLOCK:
	case SD_READ_MULTIPLE_BLOCK:
		ret = sdhc_emul_cmd_read_block(card, data);
		if (ret == 0) {
			sdhc_emul_set_r1(card, cmd);
		}
		break;
	case MMC_SEND_TUNING_BLOCK:
		ret = sdhc_emul_cmd_tuning_block(data);
		break;
	case SD_SET_BLOCK_COUNT:
		card->multi_block_count = cmd->arg & 0xFFFF;
		break;
	case SD_WRITE_SINGLE_BLOCK:
	case SD_WRITE_MULTIPLE_BLOCK:
		ret = sdhc_emul_cmd_write_block(card, data);
		if (ret == 0) {
			sdhc_emul_set_r1(card, cmd);
		}
		break;
	case SD_ERASE_BLOCK_START:
		card->erase_start = cmd->arg;
		sdhc_emul_set_r1(card, cmd);
		break;
	case SD_ERASE_BLOCK_END:
		card->erase_end = cmd->arg;
		sdhc_emul_set_r1(card, cmd);
		break;
	case SD_ERASE_BLOCK_OPERATION:
		ret = sdhc_emul_cmd_erase(card);
		if (ret == 0) {
			sdhc_emul_set_r1(card, cmd);
		}
		break;
	case SDIO_RW_DIRECT:
		ret = sdhc_emul_cmd_sdio_direct(card, cmd);
		break;
	case SDIO_RW_EXTENDED:
		ret = sdhc_emul_cmd_sdio_extended(card, cmd, data);
		break;
	case SD_APP_CMD:
		card->next_is_acmd = true;
		cmd->response[0] = (card->state << SD_R1_CURRENT_STATE_OFFSET) |
				 SD_R1_APP_CMD;
		break;
	case SD_SPI_CRC_ON_OFF:
		/* Can be ignored in emulation, this just instructs the SPI card to send a CRC*/
		if (!card->is_spi) {
			ret = -ENOTSUP;
		}
		break;
	case SD_SPI_READ_OCR:
		ret = sdhc_emul_cmd_spi_read_ocr(card, cmd);
		break;
	default:
		LOG_DBG("Unhandled CMD%d", cmd->opcode);
		ret = -ENOTSUP;
	}

	return ret;
}

/*
 * Commands an SD memory card accepts in SPI mode (Tables 7-3 and 7-4). In
 * idle state only CMD0, CMD8, ACMD41, CMD58 and CMD59 are valid (section
 * 7.2.7), plus CMD55 to issue ACMD41.
 */
static bool sdhc_emul_spi_cmd_valid(const struct sdhc_emul_card *card, uint32_t opcode,
				    bool is_acmd)
{
	bool idle = (card->state == SDHC_STATE_IDLE);

	if (is_acmd) {
		if (opcode == SD_APP_SEND_OP_COND) {
			return true;
		}
		return !idle && (opcode != SD_APP_SET_BUS_WIDTH);
	}

	switch (opcode) {
	case SD_GO_IDLE_STATE:
	case SD_SEND_IF_COND:
	case SD_APP_CMD:
	case SD_SPI_READ_OCR:
	case SD_SPI_CRC_ON_OFF:
		return true;
	case SD_SWITCH:
	case SD_SEND_CSD:
	case SD_SEND_CID:
	case SD_STOP_TRANSMISSION:
	case SD_SEND_STATUS:
	case SD_SET_BLOCK_SIZE:
	case SD_READ_SINGLE_BLOCK:
	case SD_READ_MULTIPLE_BLOCK:
	case SD_WRITE_SINGLE_BLOCK:
	case SD_WRITE_MULTIPLE_BLOCK:
	case SD_ERASE_BLOCK_START:
	case SD_ERASE_BLOCK_END:
	case SD_ERASE_BLOCK_OPERATION:
		return !idle;
	default:
		/* Includes CMD2, CMD3, CMD7 and CMD23, which SPI mode lacks */
		return false;
	}
}

/* SPI mode R1 token (section 7.3.2.1) reporting the result of a command. */
static uint32_t sdhc_emul_spi_r1(const struct sdhc_emul_card *card, int ret)
{
	uint32_t r1 = 0U;

	if (card->state == SDHC_STATE_IDLE) {
		r1 |= SD_SPI_R1IDLE_STATE;
	}
	if (ret == -ENOTSUP) {
		r1 |= SD_SPI_R1ILLEGAL_CMD_ERR;
	} else if (ret == -EINVAL) {
		r1 |= SD_SPI_R1PARAMETER_ERR;
	} else {
		/* No R1 error flag for this result */
	}

	return r1;
}

int sdhc_emul_core_request(struct sdhc_emul_card *card, struct sdhc_command *cmd,
			   struct sdhc_data *data)
{
	bool is_acmd;
	int ret;

	if (!card->card_present) {
		return -ENODEV;
	}

	is_acmd = card->next_is_acmd;
	card->next_is_acmd = false;

	if (card->inject_cmd == cmd->opcode) {
		LOG_WRN("fault inject: error on CMD%d", cmd->opcode);
		if (card->is_spi) {
			cmd->response[0] = SD_SPI_R1ILLEGAL_CMD_ERR;
		}
		return -EIO;
	}

	memset(cmd->response, 0, sizeof(cmd->response));

	if (card->is_spi && !sdhc_emul_spi_cmd_valid(card, cmd->opcode, is_acmd)) {
		LOG_DBG("%sCMD%d illegal in SPI mode", is_acmd ? "A" : "", cmd->opcode);
		ret = -ENOTSUP;
	} else if (is_acmd) {
		ret = sdhc_emul_cmd_app(card, cmd, data);
	} else {
		ret = sdhc_emul_cmd_std(card, cmd, data);
	}

	if (card->is_spi) {
		/*
		 * Every SPI response starts with R1, which replaces the SD mode
		 * status. R3 and R7 payloads are returned in response[1].
		 */
		cmd->response[0] = sdhc_emul_spi_r1(card, ret);
	}

	return ret;
}
