/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Flash configuration for XM25QH64D (Wuhan Xinxin / XMC)
 *
 * Device:      XM25QH64D
 * Density:     64 Mbit (8 MByte)
 * Interface:   Standard / Dual / Quad SPI
 * VCC:         2.7 V - 3.6 V
 * Page size:   256 bytes
 * Sector size: 4 KB  (erase command 20h)
 * Block size:  64 KB (erase command D8h)
 * Address:     24-bit (3-byte)
 * Max clock:   166 MHz (Quad SDR), 80 MHz (DTR)
 * JEDEC ID:    20h / 40h / 17h  (MFR=20h, Type=40h, Capacity=17h)
 *
 * Read sequence used: Fast Read Quad I/O (EBh), 1-4-4 SDR
 *   - Instruction : EBh on 1 pad
 *   - Address     : 24-bit on 4 pads
 *   - Mode byte   : 8 bits on 4 pads (2 mode clocks, set non-continuous = F0h)
 *   - Dummy       : 4 clocks on 4 pads (DC[1:0]=00 default)
 *   - Data        : on 4 pads
 *
 * Quad Enable: QE = bit 1 of Status Register-2; set by writing 02h via
 *   Write Status Register-2 instruction (31h).
 */

#include <flash_config.h>


__attribute__((section(".flash_conf"), used)) const fc_flexspi_nor_config_t

flexspi_config = {
	.memConfig = {
			.tag              = FC_BLOCK_TAG,
			.version          = FC_BLOCK_VERSION,
			.readSampleClkSrc = 1,
			.csHoldTime       = 3,
			.csSetupTime      = 3,
			.deviceModeCfgEnable = 1,
			.deviceModeSeq       = {.seqNum = 1, .seqId = 2},
			.deviceModeArg   = 0x02,
			.configCmdEnable = 0,
			.deviceType      = 0x1,
			.sflashPadType   = kSerialFlash_4Pads,
			.serialClkFreq   = 5,
			/* 64 Mbit = 8 MByte on port A1 */
			.sflashA1Size    = 0x800000U,
			.sflashA2Size    = 0,
			.sflashB1Size    = 0,
			.sflashB2Size    = 0,
			.lookupTable = {
					[0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,   FC_FLEXSPI_1PAD, 0xEB,
						FC_RADDR_SDR,  FC_FLEXSPI_4PAD, 0x18),
					[1] = FC_FLEXSPI_LUT_SEQ(
						FC_MODE8_SDR, FC_FLEXSPI_4PAD, 0xF0,
						FC_DUMMY_SDR,  FC_FLEXSPI_4PAD, 0x04),
					[2] = FC_FLEXSPI_LUT_SEQ(
						FC_READ_SDR,  FC_FLEXSPI_4PAD, 0x04,
						FC_STOP_EXE,   FC_FLEXSPI_1PAD, 0x00),

					[4 * 1 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,  FC_FLEXSPI_1PAD, 0x05,
						FC_READ_SDR,  FC_FLEXSPI_1PAD, 0x04),

					[4 * 2 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,   FC_FLEXSPI_1PAD, 0x31,
						FC_WRITE_SDR,  FC_FLEXSPI_1PAD, 0x01),

					[4 * 3 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,  FC_FLEXSPI_1PAD, 0x06,
						FC_STOP_EXE,  FC_FLEXSPI_1PAD, 0x00),

					[4 * 5 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,   FC_FLEXSPI_1PAD, 0x20,
						FC_RADDR_SDR,  FC_FLEXSPI_1PAD, 0x18),

					[4 * 8 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,   FC_FLEXSPI_1PAD, 0xD8,
						FC_RADDR_SDR,  FC_FLEXSPI_1PAD, 0x18),

					[4 * 9 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,   FC_FLEXSPI_1PAD, 0x32,
						FC_RADDR_SDR,  FC_FLEXSPI_1PAD, 0x18),
					[4 * 9 + 1] = FC_FLEXSPI_LUT_SEQ(
						FC_WRITE_SDR, FC_FLEXSPI_4PAD, 0x00,
						FC_STOP_EXE,   FC_FLEXSPI_1PAD, 0x00),

					[4 * 11 + 0] = FC_FLEXSPI_LUT_SEQ(
						FC_CMD_SDR,  FC_FLEXSPI_1PAD, 0xC7,
						FC_STOP_EXE,  FC_FLEXSPI_1PAD, 0x00),
			},
		},
	.pageSize = 0x100,
	.sectorSize = 0x1000,
	.ipcmdSerialClkFreq = 0,
	.blockSize = 0x10000,
	.fcb_fill[0] = 0xFFFFFFFFU,
};
