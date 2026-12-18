/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_FLASH_FLASH_MSPI_NOR_QUIRKS_ISSI_IS25WX_H_
#define ZEPHYR_DRIVERS_FLASH_FLASH_MSPI_NOR_QUIRKS_ISSI_IS25WX_H_

/* Write Volatile Configuration Register */
#define IS25WX_CMD_WRVCR          0x81U
/* Octal Output Fast Read and Octal Input Fast Program, four address bytes */
#define IS25WX_CMD_READ_OCTAL_4B  0x7CU
#define IS25WX_CMD_PP_OCTAL_4B    0x84U

/* Volatile Configuration Register addresses and values */
#define IS25WX_VCR_IO_MODE        0x00U
#define IS25WX_VCR_IO_MODE_8D_DQS 0xE7U
#define IS25WX_VCR_IO_MODE_8D     0xC7U
#define IS25WX_VCR_DUMMY_CYCLES   0x01U

/* Dummy cycles for reads from the memory array, unless set in devicetree */
#define IS25WX_READ_DUMMY_CYCLES  16U
/* Range of dummy cycles accepted by the VCR */
#define IS25WX_MIN_DUMMY_CYCLES   1U
#define IS25WX_MAX_DUMMY_CYCLES   30U
/* Dummy cycles for status and ID reads in octal DDR mode */
#define IS25WX_REG_DUMMY_CYCLES   8U

static bool is25wx_octal_ddr(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;

	return (dev_config->mspi_nor_cfg.io_mode == MSPI_IO_MODE_OCTAL) &&
	       (dev_config->mspi_nor_cfg.data_rate == MSPI_DATA_RATE_DUAL);
}

static int is25wx_write_vcr(const struct device *dev, uint32_t addr, uint8_t value)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	int rc;

	rc = cmd_wren(dev);
	if (rc < 0) {
		return rc;
	}

	set_up_xfer(dev, MSPI_TX, dev_config->control_xfer_mode);
	/* Three address bytes unless the chip was switched to 4-byte addressing before */
	dev_data->xfer.addr_length =
		(dev_data->switch_info.enter_4byte_addr != ENTER_4BYTE_ADDR_NONE) ? 4 : 3;
	dev_data->packet.address = addr;
	dev_data->packet.data_buf = &value;
	dev_data->packet.num_bytes = sizeof(value);

	return perform_xfer(dev, IS25WX_CMD_WRVCR);
}

static int is25wx_pre_init(const struct device *dev)
{
	struct flash_mspi_nor_data *dev_data = dev->data;

	if (!is25wx_octal_ddr(dev)) {
		return 0;
	}

	/* In octal DDR mode the opcode is sent on both clock edges. */
	dev_data->cmd_info.cmd_extension = CMD_EXTENSION_SAME;
	dev_data->cmd_info.read_cmd = IS25WX_CMD_READ_OCTAL_4B;
	dev_data->cmd_info.read_mode_bit_cycles = 0;
	dev_data->cmd_info.read_dummy_cycles = IS25WX_READ_DUMMY_CYCLES;
	dev_data->cmd_info.pp_cmd = IS25WX_CMD_PP_OCTAL_4B;
	dev_data->cmd_info.rdsr_addr_4 = false;
	dev_data->cmd_info.rdsr_dummy = IS25WX_REG_DUMMY_CYCLES;
	dev_data->cmd_info.rdid_addr_4 = false;
	dev_data->cmd_info.rdid_dummy = IS25WX_REG_DUMMY_CYCLES;

	return 0;
}

static int is25wx_post_switch_mode(const struct device *dev)
{
	const struct flash_mspi_nor_config *dev_config = dev->config;
	struct flash_mspi_nor_data *dev_data = dev->data;
	uint16_t dummy_cycles = dev_config->rx_dummy_specified
			      ? dev_config->mspi_nor_cfg.rx_dummy
			      : dev_data->cmd_info.read_dummy_cycles;
	int rc;

	if (dev_config->mspi_nor_cfg.io_mode != MSPI_IO_MODE_OCTAL) {
		return 0;
	}

	if (!is25wx_octal_ddr(dev)) {
		LOG_ERR("Octal mode is supported only with dual data rate");
		return -ENOTSUP;
	}

	if ((dummy_cycles < IS25WX_MIN_DUMMY_CYCLES) || (dummy_cycles > IS25WX_MAX_DUMMY_CYCLES)) {
		LOG_ERR("%u dummy cycles not supported", dummy_cycles);
		return -EINVAL;
	}

	/* Both writes are sent in 1S-1S-1S. The second one switches the chip to octal DDR. */
	rc = is25wx_write_vcr(dev, IS25WX_VCR_DUMMY_CYCLES, (uint8_t)dummy_cycles);
	if (rc < 0) {
		return rc;
	}

	return is25wx_write_vcr(dev, IS25WX_VCR_IO_MODE,
				dev_config->mspi_nor_cfg.dqs_enable ? IS25WX_VCR_IO_MODE_8D_DQS
								    : IS25WX_VCR_IO_MODE_8D);
}

static struct flash_mspi_nor_quirks flash_quirks_issi_is25wx = {
	.pre_init = is25wx_pre_init,
	.post_switch_mode = is25wx_post_switch_mode,
};

#endif /* ZEPHYR_DRIVERS_FLASH_FLASH_MSPI_NOR_QUIRKS_ISSI_IS25WX_H_ */
