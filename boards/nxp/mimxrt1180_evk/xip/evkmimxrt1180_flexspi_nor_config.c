/*
 * Copyright 2018-2024 NXP
 * All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "evkmimxrt1180_flexspi_nor_config.h"

/* clang-format off */
#if defined(XIP_EXTERNAL_FLASH) && (XIP_EXTERNAL_FLASH == 1) && \
	defined(CONFIG_NXP_IMXRT_BOOT_HEADER) && defined(CONFIG_BOOT_FLEXSPI_NOR)
/* clang-format on */

#if defined(USE_HYPERRAM)
__attribute__((section(".boot_hdr.xmcd_data"), used))

const uint32_t xmcd_data[] = {
	0xC002000C, /* FlexSPI instance 2 */
	0xC1000800, /* Option words = 2 */
	0x00010000  /* PINMUX Secondary group */
};

#endif

#if defined(USE_SDRAM)
__attribute__((section(".boot_hdr.xmcd_data"), used))

const uint32_t xmcd_data[] = {
	0xC010000DU, /* SEMC -> SDRAM */
	0xC80001A1U, /* SDRAM config */
	0x00008000U, /* SDRAM config */
	0X00000002U  /* SDRAM config */
};

#endif

__attribute__((section(".boot_hdr.conf"), used))

/*
 * FlexSPI nor flash configuration block
 * Note:
 *    Below setting is special for EVK board flash, to achieve maximum
 *    access performance. For other boards or flash, may leave it 0 or
 *    delete fdcb_data, which means auto probe.
 */

/* clang-format off */
#define FLASH_DUMMY_CYCLES 0x06

const flexspi_nor_config_t qspi_flash_nor_config = {
	.mem_config = {
		.tag		  = FLEXSPI_CFG_BLK_TAG,
		.version          = FLEXSPI_CFG_BLK_VERSION,
		.read_sample_clk_src = FLEXSPI_READ_SAMPLE_CLK_LOOPBACK_FROM_DQS_PAD,
		.cs_hold_time       = 3u,
		.cs_setup_time      = 3u,
		/* Enable DDR mode, Wordaddassable, Safe configuration,
		 * Differential clock
		 */
		.controller_misc_option = 0x10,
		.device_type           = FLEXSPI_DEVICE_TYPE_SERIAL_NOR,
		.sflash_pad_type        = SERIAL_FLASH_4_PADS,
		.serial_clk_freq        = FLEXSPI_SERIAL_CLK_133MHZ,
		.sflash_a1_size         = 16u * 1024u * 1024u,

		.config_mode_type[0] = DEVICE_CONFIG_CMD_TYPE_GENERIC,

		.lookup_table = {
			/* Read LUTs */
			[0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD, 0xEB,
				RADDR_SDR, FLEXSPI_4PAD, 0x18),
			[1] = FLEXSPI_LUT_SEQ(DUMMY_SDR, FLEXSPI_4PAD,
			FLASH_DUMMY_CYCLES, READ_SDR, FLEXSPI_4PAD, 0x04),

			/* Read Status LUTs */
			[4 * 1 + 0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD,
			0x05, READ_SDR, FLEXSPI_1PAD, 0x04),

			/* Write Enable LUTs */
			[4 * 3 + 0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD,
			0x06, STOP, FLEXSPI_1PAD, 0x0),

			/* Erase Sector LUTs */
			[4 * 5 + 0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD,
			 0x20, RADDR_SDR, FLEXSPI_1PAD, 0x18),

			/* Erase Block LUTs */
			[4 * 8 + 0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD,
			 0xD8, RADDR_SDR, FLEXSPI_1PAD, 0x18),

			/* Pape Program LUTs */
			[4 * 9 + 0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD,
			 0x02, RADDR_SDR, FLEXSPI_1PAD, 0x18),
			[4 * 9 + 1] = FLEXSPI_LUT_SEQ(WRITE_SDR, FLEXSPI_1PAD,
			 0x04, STOP, FLEXSPI_1PAD, 0x0),

			/* Erase Chip LUTs */
			[4 * 11 + 0] = FLEXSPI_LUT_SEQ(CMD_SDR, FLEXSPI_1PAD,
			 0x60, STOP, FLEXSPI_1PAD, 0x0),
		},
	},
	.page_size           = 256u,
	.sector_size         = 4u * 1024u,
	.ipcmd_serial_clk_freq = 0x1,
	.block_size          = 64u * 1024u,
	.is_uniform_block_size = false,
};
/* clang-format on */

#endif
