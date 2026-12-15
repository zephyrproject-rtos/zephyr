/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>

#define XIP_FLASH_NODE DT_CHOSEN(zephyr_flash)

/* MCXA577 ROM FlexSPI configuration block followed by the image version. */
static const uint32_t flexspi_fcb[0x204 / sizeof(uint32_t)]
	__attribute__((section(".flexspi_fcb"), used)) = {
		[0x000 / 4] = 0x42464346U, /* FCB tag */
		[0x004 / 4] = 0x56010400U, /* FCB version 1.4.0 */
		[0x00c / 4] = 0x00030301U, /* DQS loopback, CS hold/setup time of 3 */
		[0x040 / 4] = BIT(4),      /* Enable safe configuration frequency */
		[0x044 / 4] = 0x00010401U, /* Serial NOR, four pads, 30 MHz */
		[0x050 / 4] = DT_REG_SIZE(XIP_FLASH_NODE), /* A1 flash size */

		/* W25Q64JVSSIQ LUT for the MCXA577 ROM. */
		[0x080 / 4] = 0x0a1804ebU,
		[0x084 / 4] = 0x32041e00U,
		[0x088 / 4] = 0x00002604U,
		[0x090 / 4] = 0x24040405U,
		[0x0b0 / 4] = 0x00000406U,
		[0x0d0 / 4] = 0x08180420U,
		[0x100 / 4] = 0x081804d8U,
		[0x110 / 4] = 0x08180402U,
		[0x114 / 4] = 0x00002004U,
		[0x130 / 4] = 0x00000460U,

		[0x1c0 / 4] = 256U, /* Page size */
		[0x1c4 / 4] = DT_PROP(XIP_FLASH_NODE, erase_block_size),
		[0x1c8 / 4] = 1U,          /* IP command clock */
		[0x1d0 / 4] = 65536U,      /* Block size */
		[0x200 / 4] = 0xfffe0001U, /* Image version and its complement */
};
