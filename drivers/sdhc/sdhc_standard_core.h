/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-FileCopyrightText: Copyright 2026, Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_STANDARD_CORE_H_
#define ZEPHYR_DRIVERS_SDHC_SDHC_STANDARD_CORE_H_

/**
 * @file sdhc_standard_core.h
 * @brief Standard SD Host Controller core for specification-compliant drivers.
 *
 * This header provides the register map, bit definitions, shared
 * config/data structures, and initialization helpers for host controllers that
 * conform to the SD Host Controller Simplified Specification.
 *
 * Vendor drivers built on top of this core are expected to use the structures
 * and helpers defined here rather than duplicating equivalent logic.  The API
 * surface will grow as additional common functionality is extracted from vendor
 * drivers; always check this header before adding new controller-level code to
 * a vendor driver.
 */

#include <zephyr/drivers/sdhc.h>
#include <zephyr/kernel.h>
#include "sdhc_common.h"

/**
 * @name SD host standard registers
 *
 * SD Specifications Part A2
 * SD Host Controller Simplified Specification
 * Version 3.00
 * @{
 */
#define SDHC_REG_SDMA_SYS_ADDR_ARG2 0x000 /**< SDMA System Address / Argument 2 Register (u32) */
#define SDHC_REG_BLOCK_SIZE         0x004 /**< Block Size Register (u16) */
#define SDHC_REG_BLOCK_COUNT        0x006 /**< Block Count Register (u16) */
#define SDHC_REG_ARGUMENT1          0x008 /**< Argument 1 Register (u32) */
#define SDHC_REG_TRANSFER_MODE      0x00C /**< Transfer Mode Register (u16) */
#define SDHC_REG_COMMAND            0x00E /**< Command Register (u16) */
#define SDHC_REG_RESPONSE_0_1       0x010 /**< Response Register (u32) */
#define SDHC_REG_RESPONSE_2_3       0x014 /**< Response Register (u32) */
#define SDHC_REG_RESPONSE_4_5       0x018 /**< Response Register (u32) */
#define SDHC_REG_RESPONSE_6_7       0x01C /**< Response Register (u32) */
#define SDHC_REG_BUF_DATA_PORT      0x020 /**< Buffer Data Port Register (u32) */
#define SDHC_REG_PRESENT_STATE      0x024 /**< Present State Register (u32) */
#define SDHC_REG_HOST_CTRL1         0x028 /**< Host Control 1 Register (u8) */
#define SDHC_REG_POWER_CTRL         0x029 /**< Power Control Register (u8) */
#define SDHC_REG_BLOCK_GAP_CTRL     0x02A /**< Block Gap Control Register (u8) */
#define SDHC_REG_WAKEUP_CTRL        0x02B /**< Wakeup Control Register (u8) */
#define SDHC_REG_CLOCK_CTRL         0x02C /**< Clock Control Register (u16) */
#define SDHC_REG_TIMEOUT_CTRL       0x02E /**< Timeout Control Register (u8) */
#define SDHC_REG_SW_RESET           0x02F /**< Software Reset Register (u8) */
#define SDHC_REG_NORMAL_INT_STAT    0x030 /**< Normal Interrupt Status Register (u16) */
#define SDHC_REG_ERROR_INT_STAT     0x032 /**< Error Interrupt Status Register (u16) */
#define SDHC_REG_NORMAL_INT_STAT_EN 0x034 /**< Normal Interrupt Status Enable Register (u16) */
#define SDHC_REG_ERROR_INT_STAT_EN  0x036 /**< Error Interrupt Status Enable Register (u16) */
#define SDHC_REG_NORMAL_INT_SIG_EN  0x038 /**< Normal Interrupt Signal Enable Register (u16) */
#define SDHC_REG_ERROR_INT_SIG_EN   0x03A /**< Error Interrupt Signal Enable Register (u16) */
#define SDHC_REG_AUTO_CMD_ERR_STAT  0x03C /**< Auto CMD Error Status Register (u16) */
#define SDHC_REG_HOST_CTRL2         0x03E /**< Host Control 2 Register (u16) */
#define SDHC_REG_CAPABILITIES       0x040 /**< Capabilities Register (u64) */
#define SDHC_REG_MAX_CURRENT_CAP    0x048 /**< Maximum Current Capabilities Register (u64) */
#define SDHC_REG_FORCE_EVT_AUTO_CMD_ERR 0x050 /**< Force Event - Auto CMD Error Status (u16) */
#define SDHC_REG_FORCE_EVT_ERR_INT_STAT 0x052 /**< Force Event - Error Interrupt Status (u16) */
#define SDHC_REG_ADMA_ERR_STAT          0x054 /**< ADMA Error Status Register (u8) */
#define SDHC_REG_ADMA_SYS_ADDR          0x058 /**< ADMA System Address Register (u64) */
#define SDHC_REG_PRESET_INIT            0x060 /**< Preset Value for Initialization (u16) */
#define SDHC_REG_PRESET_DEFAULT         0x062 /**< Preset Value for Default Speed (u16) */
#define SDHC_REG_PRESET_HIGH_SPEED      0x064 /**< Preset Value for High Speed (u16) */
#define SDHC_REG_PRESET_SDR12           0x066 /**< Preset Value for SDR12 (u16) */
#define SDHC_REG_PRESET_SDR25           0x068 /**< Preset Value for SDR25 (u16) */
#define SDHC_REG_PRESET_SDR50           0x06A /**< Preset Value for SDR50 (u16) */
#define SDHC_REG_PRESET_SDR104          0x06C /**< Preset Value for SDR104 (u16) */
#define SDHC_REG_PRESET_DDR50           0x06E /**< Preset Value for DDR50 (u16) */
#define SDHC_REG_SHARED_BUS_CTRL        0x0E0 /**< Shared Bus Control Register (u32) */
#define SDHC_REG_SLOT_INT_STAT          0x0FC /**< Slot Interrupt Status Register (u16) */
#define SDHC_REG_HOST_CTRL_VER          0x0FE /**< Host Controller Version Register (u16) */
/** @} */

/**
 * @name Present State Register Bits
 * @{
 */
#define SDHC_PRESENT_STATE_CMD_INHIBIT   BIT(0)
#define SDHC_PRESENT_STATE_DAT_INHIBIT   BIT(1)
#define SDHC_PRESENT_STATE_WRITE_ENABLE  BIT(10)
#define SDHC_PRESENT_STATE_READ_ENABLE   BIT(11)
#define SDHC_PRESENT_STATE_CARD_INSERTED BIT(16)
#define SDHC_PRESENT_STATE_CARD_STABLE   BIT(17)
#define SDHC_PRESENT_STATE_DAT0          BIT(20)
#define SDHC_PRESENT_STATE_DAT1          BIT(21)
#define SDHC_PRESENT_STATE_DAT_MASK      GENMASK(23, 20)
/** @} */

/**
 * @name Host Control 1 Register Bits
 *
 * DMA selection encodings below use the SDHCI v3 addressing model. In v4
 * mode, address width is selected separately in Host Control 2.
 * @{
 */
#define SDHC_HOST_CTRL1_WIDTH4       BIT(1)
#define SDHC_HOST_CTRL1_HIGH_SPEED   BIT(2)
#define SDHC_HOST_CTRL1_DMA_MASK     GENMASK(4, 3)
#define SDHC_HOST_CTRL1_DMA_ADMA2    BIT(4)
#define SDHC_HOST_CTRL1_DMA_ADMA2_64 GENMASK(4, 3)
#define SDHC_HOST_CTRL1_WIDTH8       BIT(5)
/** @} */

/**
 * @name Power Control Register Bits
 * @{
 */
#define SDHC_POWER_CTRL_BUS_POWER    BIT(0)
#define SDHC_POWER_CTRL_VOLTAGE_MASK GENMASK(3, 1)
#define SDHC_POWER_CTRL_VOLTAGE_330  (7U << 1)
#define SDHC_POWER_CTRL_VOLTAGE_300  (6U << 1)
#define SDHC_POWER_CTRL_VOLTAGE_180  (5U << 1)
/** @} */

/**
 * @name Clock Control Register Bits
 * @{
 */
#define SDHC_CLOCK_CONTROL_INTERNAL    BIT(0)
#define SDHC_CLOCK_CONTROL_STABLE      BIT(1)
#define SDHC_CLOCK_CONTROL_CARD        BIT(2)
#define SDHC_CLOCK_CONTROL_PLL         BIT(3)
#define SDHC_CLOCK_CONTROL_PROG        BIT(5)
#define SDHC_CLOCK_CONTROL_DIV_MASK    GENMASK(15, 6)
#define SDHC_CLOCK_CONTROL_DIV_HI_MASK GENMASK(7, 6)
#define SDHC_CLOCK_CONTROL_DIV_LO_MASK GENMASK(15, 8)
/** SDCLK Frequency Select and Clock Generator Select */
#define SDHC_CLOCK_CONTROL_PARAMS_MASK (SDHC_CLOCK_CONTROL_DIV_MASK | SDHC_CLOCK_CONTROL_PROG)
/** @} */

/** Largest SDCLK Frequency Select value of the 10-bit Divided Clock Mode. */
#define SDHC_CLOCK_DIV_MAX_10BIT 0x3ffU
/** Largest SDCLK Frequency Select value of the 8-bit Divided Clock Mode. */
#define SDHC_CLOCK_DIV_MAX_8BIT  0x80U
/** Timeout for Internal Clock Stable, in milliseconds. */
#define SDHC_CLOCK_STABLE_TIMEOUT_MS 150U

/** Maximum Timeout Control value, excluding the reserved value 0xf. */
#define SDHC_TIMEOUT_CTRL_MAX 0x0eU

/**
 * @name Software Reset Register Bits
 * @{
 */
#define SDHC_SW_RESET_ALL  BIT(0)
#define SDHC_SW_RESET_CMD  BIT(1)
#define SDHC_SW_RESET_DATA BIT(2)
/** @} */

/**
 * @name Normal Interrupt Status Register Bits
 * @{
 */
#define SDHC_NORMAL_INT_STAT_CMD_COMPLETE      BIT(0)
#define SDHC_NORMAL_INT_STAT_TRANSFER_COMPLETE BIT(1)
#define SDHC_NORMAL_INT_STAT_BUF_WRITE_READY   BIT(4)
#define SDHC_NORMAL_INT_STAT_BUF_READ_READY    BIT(5)
#define SDHC_NORMAL_INT_STAT_CARD_INSERTION    BIT(6)
#define SDHC_NORMAL_INT_STAT_CARD_REMOVAL      BIT(7)
#define SDHC_NORMAL_INT_STAT_CARD              BIT(8)
#define SDHC_NORMAL_INT_STAT_RETUNING_EVENT    BIT(12)
#define SDHC_NORMAL_INT_STAT_ERROR             BIT(15)
/** @} */

/**
 * @name Error Interrupt Status Register Bits
 * @{
 */
#define SDHC_ERROR_INT_STAT_CMD_TIMEOUT   BIT(0)
#define SDHC_ERROR_INT_STAT_CMD_CRC       BIT(1)
#define SDHC_ERROR_INT_STAT_CMD_END_BIT   BIT(2)
#define SDHC_ERROR_INT_STAT_CMD_INDEX     BIT(3)
#define SDHC_ERROR_INT_STAT_DATA_TIMEOUT  BIT(4)
#define SDHC_ERROR_INT_STAT_DATA_CRC      BIT(5)
#define SDHC_ERROR_INT_STAT_DATA_END_BIT  BIT(6)
#define SDHC_ERROR_INT_STAT_AUTO_CMD      BIT(8)
#define SDHC_ERROR_INT_STAT_ADMA          BIT(9)
#define SDHC_ERROR_INT_STAT_CMD_LINE_MASK GENMASK(3, 0)
#define SDHC_ERROR_INT_STAT_DAT_LINE_MASK GENMASK(6, 4)
#define SDHC_ERROR_INT_STAT_MASK          GENMASK(15, 0)
/** @} */

/**
 * @name Combined interrupt status
 *
 * The Normal and Error Interrupt Status registers, and their Status Enable and
 * Signal Enable counterparts, each share one 32-bit word. The core accesses
 * them as 32-bit values: normal interrupt bits in bits 15-0, error interrupt
 * bits in bits 31-16.
 * @{
 */
#define SDHC_INT_STAT_ERROR_SHIFT 16
/** Convert Error Interrupt Status bits to their combined status position. */
#define SDHC_INT_STAT_ERROR(bits) ((uint32_t)(bits) << SDHC_INT_STAT_ERROR_SHIFT)
/** @} */

/**
 * @name Transfer Mode Register Bits
 * @{
 */
#define SDHC_TRANSFER_MODE_DMA_EN     BIT(0)
#define SDHC_TRANSFER_MODE_COUNT      BIT(1)
#define SDHC_TRANSFER_MODE_AUTO_CMD12 BIT(2)
#define SDHC_TRANSFER_MODE_AUTO_CMD23 BIT(3)
#define SDHC_TRANSFER_MODE_READ       BIT(4)
#define SDHC_TRANSFER_MODE_MULTI      BIT(5)
/** @} */

/**
 * @name Command Register Bits
 * @{
 */
#define SDHC_COMMAND_RESP_NONE    0U
#define SDHC_COMMAND_RESP_136     1U
#define SDHC_COMMAND_RESP_48      2U
#define SDHC_COMMAND_RESP_48_BUSY 3U
#define SDHC_COMMAND_CRC          BIT(3)
#define SDHC_COMMAND_INDEX        BIT(4)
#define SDHC_COMMAND_DATA         BIT(5)
#define SDHC_COMMAND_ABORT        (3U << 6)
#define SDHC_COMMAND_OPCODE_SHIFT 8
/** @} */

/**
 * @name Host Control 2 Register Bits
 * @{
 */
#define SDHC_HOST_CTRL2_UHS_MASK    GENMASK(2, 0)
#define SDHC_HOST_CTRL2_UHS_SDR25   BIT(0)
#define SDHC_HOST_CTRL2_UHS_SDR50   BIT(1)
#define SDHC_HOST_CTRL2_UHS_SDR104  GENMASK(1, 0)
#define SDHC_HOST_CTRL2_UHS_DDR50   BIT(2)
#define SDHC_HOST_CTRL2_V18         BIT(3)
#define SDHC_HOST_CTRL2_DRV_MASK    GENMASK(5, 4)
#define SDHC_HOST_CTRL2_DRV_TYPE_A  BIT(4)
#define SDHC_HOST_CTRL2_DRV_TYPE_C  BIT(5)
#define SDHC_HOST_CTRL2_DRV_TYPE_D  GENMASK(5, 4)
#define SDHC_HOST_CTRL2_EXEC_TUNING BIT(6)
#define SDHC_HOST_CTRL2_TUNED       BIT(7)
#define SDHC_HOST_CTRL2_PRESET      BIT(15)
/** @} */

/**
 * @name Host Controller Version Register Fields
 * @{
 */
#define SDHC_HOST_CTRL_VER_SPEC_MASK GENMASK(7, 0)
#define SDHC_HOST_CTRL_VER_SPEC_300  0x02U
/** @} */

/**
 * @name ADMA2 Descriptor Fields (16-bit Length Mode)
 *
 * SD Host Controller Simplified Specification v4.20, sections 1.13.2 and
 * 1.13.3.1. A zero 16-bit length encodes 64 KiB; v4.10 also defines a
 * separate 26-bit length mode.
 * @{
 */
#define SDHC_ADMA2_MAX_LENGTH_16BIT 65536U
#define SDHC_ADMA2_ATTR_VALID       BIT(0)
#define SDHC_ADMA2_ATTR_END         BIT(1)
#define SDHC_ADMA2_ATTR_TRAN        BIT(5)
/** @} */

/** @brief SDHCI v3-compatible 32-bit ADMA2 descriptor. */
struct sdhc_adma2_desc {
	uint16_t attribute; /**< Descriptor attributes. */
	uint16_t length;    /**< Transfer length; zero encodes 64 KiB. */
	uint32_t address;   /**< Data address. */
} __packed;

/**
 * @brief SDHCI v3-compatible 64-bit ADMA2 descriptor (12-byte format).
 *
 * Host Version 4 Enable must be clear; v4 mode uses a 16-byte descriptor.
 */
struct sdhc_adma2_desc64 {
	uint16_t attribute;    /**< Descriptor attributes. */
	uint16_t length;       /**< Transfer length; zero encodes 64 KiB. */
	uint32_t address_low;  /**< Low 32 bits of the data address. */
	uint32_t address_high; /**< High 32 bits of the data address. */
} __packed;

BUILD_ASSERT(sizeof(struct sdhc_adma2_desc) == 8U);
BUILD_ASSERT(sizeof(struct sdhc_adma2_desc64) == 12U);

/**
 * @name Capabilities Register Bits
 * @{
 */
#define SDHC_REG_CAPABILITIES_TCF_MASK     0x3f
#define SDHC_REG_CAPABILITIES_TCF_SHIFT    0
#define SDHC_REG_CAPABILITIES_TCU_MASK     BIT64(7)
#define SDHC_REG_CAPABILITIES_BCF_MASK     (0xffULL << 8)
#define SDHC_REG_CAPABILITIES_BCF_SHIFT    8
#define SDHC_REG_CAPABILITIES_MBL_MASK     (0x3ULL << 16)
#define SDHC_REG_CAPABILITIES_MBL_SHIFT    16
#define SDHC_REG_CAPABILITIES_8B_MASK      BIT64(18)
#define SDHC_REG_CAPABILITIES_ADMA2_MASK   BIT64(19)
#define SDHC_REG_CAPABILITIES_HSS_MASK     BIT64(21)
#define SDHC_REG_CAPABILITIES_SDMA_MASK    BIT64(22)
#define SDHC_REG_CAPABILITIES_SRS_MASK     BIT64(23)
#define SDHC_REG_CAPABILITIES_VS33_MASK    BIT64(24)
#define SDHC_REG_CAPABILITIES_VS30_MASK    BIT64(25)
#define SDHC_REG_CAPABILITIES_VS18_MASK    BIT64(26)
#define SDHC_REG_CAPABILITIES_64B_MASK     BIT64(28)
#define SDHC_REG_CAPABILITIES_AIS_MASK     BIT64(29)
#define SDHC_REG_CAPABILITIES_ST_MASK      (0x3ULL << 30)
#define SDHC_REG_CAPABILITIES_ST_SHIFT     30
#define SDHC_REG_CAPABILITIES_SDR50_MASK   BIT64(32)
#define SDHC_REG_CAPABILITIES_SDR104_MASK  BIT64(33)
#define SDHC_REG_CAPABILITIES_DDR50_MASK   BIT64(34)
#define SDHC_REG_CAPABILITIES_DTA_MASK     BIT64(36)
#define SDHC_REG_CAPABILITIES_DTC_MASK     BIT64(37)
#define SDHC_REG_CAPABILITIES_DTD_MASK     BIT64(38)
#define SDHC_REG_CAPABILITIES_TCRT_MASK    (0xfULL << 40)
#define SDHC_REG_CAPABILITIES_TCRT_SHIFT   40
#define SDHC_REG_CAPABILITIES_UTSDR50_MASK BIT64(45)
#define SDHC_REG_CAPABILITIES_RTM_MASK     (0x3ULL << 46)
#define SDHC_REG_CAPABILITIES_RTM_SHIFT    46
#define SDHC_REG_CAPABILITIES_CM_MASK      (0xffULL << 48)
#define SDHC_REG_CAPABILITIES_CM_SHIFT     48
/** @} */

/**
 * @name Block Size Register Bits
 * @{
 */
#define SDHC_REG_BLOCK_SIZE_XFER_MASK        0x0fffU
#define SDHC_REG_BLOCK_SIZE_SDMA_BDARY_SHIFT 12U
#define SDHC_REG_BLOCK_SIZE_SDMA_BDARY_MASK  0x7U
#define SDHC_REG_BLOCK_SIZE_SDMA_BDARY_512K  7U
#define SDHC_REG_BLOCK_SIZE_MAKE(boundary, size)                                                   \
	((uint16_t)((((boundary) & SDHC_REG_BLOCK_SIZE_SDMA_BDARY_MASK)                            \
		     << SDHC_REG_BLOCK_SIZE_SDMA_BDARY_SHIFT) |                                    \
		    ((size) & SDHC_REG_BLOCK_SIZE_XFER_MASK)))
#define SDHC_STANDARD_MAX_BLOCK_SIZE 2048U
/** @} */

/**
 * @name Transfer Mode Register Bits
 * @{
 */
#define SDHC_REG_TRANSFER_MODE_DMA_EN        BIT(0)
#define SDHC_REG_TRANSFER_MODE_BLK_CNT_EN    BIT(1)
#define SDHC_REG_TRANSFER_MODE_AUTO_CMD_MASK GENMASK(3, 2)
#define SDHC_REG_TRANSFER_MODE_AUTO_CMD12    BIT(2)
#define SDHC_REG_TRANSFER_MODE_AUTO_CMD23    BIT(3)
#define SDHC_REG_TRANSFER_MODE_DTD_READ      BIT(4)
#define SDHC_REG_TRANSFER_MODE_MULTI_BLK_SEL BIT(5)
/** @} */

/**
 * @name Command Register Bits
 * @{
 */
#define SDHC_REG_COMMAND_RESP_NONE      0x00U
#define SDHC_REG_COMMAND_RESP_136       0x01U
#define SDHC_REG_COMMAND_RESP_48        0x02U
#define SDHC_REG_COMMAND_RESP_48_BUSY   0x03U
#define SDHC_REG_COMMAND_CRC_CHECK_EN   BIT(3)
#define SDHC_REG_COMMAND_INDEX_CHECK_EN BIT(4)
#define SDHC_REG_COMMAND_DATA_PRESENT   BIT(5)
#define SDHC_REG_COMMAND_MAKE(idx, flags)                                                          \
	((uint16_t)((((idx) & 0x3fU) << 8U) | ((flags) & 0xffU)))
/** @} */

/**
 * @name Present State Register Bits
 * @{
 */
#define SDHC_REG_PRESENT_STATE_CMD_INHIBIT   BIT(0)
#define SDHC_REG_PRESENT_STATE_DAT_INHIBIT   BIT(1)
#define SDHC_REG_PRESENT_STATE_BUF_WRITE_EN  BIT(10)
#define SDHC_REG_PRESENT_STATE_BUF_READ_EN   BIT(11)
#define SDHC_REG_PRESENT_STATE_CARD_INSERTED BIT(16)
#define SDHC_REG_PRESENT_STATE_DAT0_LEVEL    BIT(20)
/** @} */

/**
 * @name Host Control 1 Register Bits
 * @{
 */
#define SDHC_REG_HOST_CTRL1_4BIT_BUS         BIT(1)
#define SDHC_REG_HOST_CTRL1_HIGH_SPEED       BIT(2)
#define SDHC_REG_HOST_CTRL1_DMA_SEL_MASK     (BIT(3) | BIT(4))
#define SDHC_REG_HOST_CTRL1_DMA_SEL_ADMA2_32 BIT(4)
#define SDHC_REG_HOST_CTRL1_8BIT_BUS         BIT(5)
/** @} */

/**
 * @name Power Control Register Bits
 * @{
 */
#define SDHC_REG_POWER_CTRL_BUS_POWER BIT(0)
#define SDHC_REG_POWER_CTRL_VOLT_180  0x0aU
#define SDHC_REG_POWER_CTRL_VOLT_300  0x0cU
#define SDHC_REG_POWER_CTRL_VOLT_330  0x0eU
/** @} */

/**
 * @name Clock Control Register Bits
 * @{
 */
#define SDHC_REG_CLOCK_CTRL_INT_CLK_EN          BIT(0)
#define SDHC_REG_CLOCK_CTRL_INT_CLK_STABLE      BIT(1)
#define SDHC_REG_CLOCK_CTRL_SD_CLK_EN           BIT(2)
#define SDHC_REG_CLOCK_CTRL_CLK_GEN_SEL         BIT(5)
#define SDHC_REG_CLOCK_CTRL_FREQ_SEL_UPPER_SHIFT 6U
#define SDHC_REG_CLOCK_CTRL_FREQ_SEL_SHIFT      8U
#define SDHC_REG_CLOCK_CTRL_FREQ_SEL_MASK       0xffU
#define SDHC_REG_CLOCK_CTRL_FREQ_SEL_UPPER_MASK 0x300U
#define SDHC_REG_CLOCK_CTRL_FREQ_SEL_BITS       8U
#define SDHC_REG_CLOCK_CTRL_MAX_DIV_V2          256U
#define SDHC_REG_CLOCK_CTRL_MAX_DIV_V3          2046U
#define SDHC_REG_CLOCK_CTRL_MAX_DIV_PROG        1024U
/** @} */

/**
 * @name Timeout Control Register Bits
 * @{
 */
#define SDHC_REG_TIMEOUT_CTRL_MAX 0x0eU
/** @} */

/**
 * @name Software Reset Register Bits
 * @{
 */
#define SDHC_REG_SW_RESET_ALL BIT(0)
#define SDHC_REG_SW_RESET_CMD BIT(1)
#define SDHC_REG_SW_RESET_DAT BIT(2)
/** @} */

/**
 * @name Normal and Error Interrupt Register Bits (combined 32-bit view at 0x030)
 * @{
 */
#define SDHC_REG_INT_CMD_COMPLETE    BIT(0)
#define SDHC_REG_INT_XFER_COMPLETE   BIT(1)
#define SDHC_REG_INT_DMA             BIT(3)
#define SDHC_REG_INT_BUF_WRITE_READY BIT(4)
#define SDHC_REG_INT_BUF_READ_READY  BIT(5)
#define SDHC_REG_INT_ERROR           BIT(15)
#define SDHC_REG_INT_ERR_CMD_TIMEOUT BIT(16)
#define SDHC_REG_INT_ERR_DAT_TIMEOUT BIT(20)
#define SDHC_REG_INT_ERR_TIMEOUT     (SDHC_REG_INT_ERR_CMD_TIMEOUT | SDHC_REG_INT_ERR_DAT_TIMEOUT)
#define SDHC_REG_INT_CMD_MASK        (SDHC_REG_INT_CMD_COMPLETE | GENMASK(19, 16))
#define SDHC_REG_INT_DATA_MASK                                                                     \
	(SDHC_REG_INT_XFER_COMPLETE | SDHC_REG_INT_DMA | SDHC_REG_INT_BUF_WRITE_READY |            \
	 SDHC_REG_INT_BUF_READ_READY | GENMASK(28, 20))
#define SDHC_REG_INT_ALL_MASK 0xffffffffU
/** @} */

/**
 * @name Host Control 2 Register Bits
 * @{
 */
#define SDHC_REG_HOST_CTRL2_UHS_MASK     0x0007U
#define SDHC_REG_HOST_CTRL2_UHS_SDR12    0x0000U
#define SDHC_REG_HOST_CTRL2_UHS_SDR25    0x0001U
#define SDHC_REG_HOST_CTRL2_UHS_SDR50    0x0002U
#define SDHC_REG_HOST_CTRL2_UHS_SDR104   0x0003U
#define SDHC_REG_HOST_CTRL2_UHS_DDR50    0x0004U
#define SDHC_REG_HOST_CTRL2_18V_SIG_EN   BIT(3)
#define SDHC_REG_HOST_CTRL2_EXEC_TUNING  BIT(6)
#define SDHC_REG_HOST_CTRL2_SAMP_CLK_SEL BIT(7)
/** @} */

/**
 * @name Host Controller Version Register Bits
 * @{
 */
#define SDHC_REG_HOST_CTRL_VER_SPEC_MASK 0x00ffU
#define SDHC_REG_HOST_CTRL_VER_SPEC_200  1U
#define SDHC_REG_HOST_CTRL_VER_SPEC_300  2U
/** @} */

/**
 * @name ADMA2 32-bit Descriptor Definitions
 * @{
 */
#define SDHC_STANDARD_ADMA2_ALIGN   4U
#define SDHC_STANDARD_ADMA2_MAX_LEN 65536U

#define SDHC_ADMA2_DESC_VALID BIT(0)
#define SDHC_ADMA2_DESC_END   BIT(1)
#define SDHC_ADMA2_DESC_INT   BIT(2)
#define SDHC_ADMA2_DESC_TRAN  BIT(5)

/** Maximum number of attempts for tuning */
#define SDHC_STANDARD_TUNING_MAX_ATTEMPTS 40U

/** Number of clock cycles to send SD card at init */
#define SDHC_STANDARD_INIT_CLOCK_CYCLES 74U
/** Minimum delay in microseconds for SD card initialization */
#define SDHC_STANDARD_MIN_INIT_DELAY_US 1000U

/** @brief 32-bit ADMA2 descriptor entry (SD Host Controller Spec v3.00). */
struct sdhc_standard_adma2_desc32 {
	uint16_t attr;
	uint16_t len;
	uint32_t addr;
} __packed __aligned(SDHC_STANDARD_ADMA2_ALIGN);
/** @} */

/**
 * @brief Callback table for the SDHC standard host controller.
 *
 * This structure holds function pointers that a host driver may provide to
 * customize or extend the behavior of the standard host core.  The table is
 * expected to grow as new optional extension points are added to the core;
 * any entry left NULL causes the core to use its built-in default behavior
 * for that operation.
 *
 * Currently the table only contains I/O accessor hooks, enabled by
 * @kconfig{CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS}.  These allow a host
 * driver to override the default memory-mapped register access, which is
 * useful when:
 * - The host controller uses non-standard register layouts or offsets that
 *   differ from the SD Host Controller Specification.
 * - Register access requires additional side effects (e.g., lock acquisition,
 *   byte-swapping, or indirect addressing through a vendor-specific bridge).
 */
#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
struct sdhc_standard_host_ops {
	/** @brief Read an 8-bit register. See @ref sdhc_standard_read8. */
	uint8_t (*read8)(const struct device *dev, uint32_t reg);

	/** @brief Write an 8-bit register. See @ref sdhc_standard_write8. */
	void (*write8)(const struct device *dev, uint32_t reg, uint8_t value);

	/** @brief Read a 16-bit register. See @ref sdhc_standard_read16. */
	uint16_t (*read16)(const struct device *dev, uint32_t reg);

	/** @brief Write a 16-bit register. See @ref sdhc_standard_write16. */
	void (*write16)(const struct device *dev, uint32_t reg, uint16_t value);

	/** @brief Read a 32-bit register. See @ref sdhc_standard_read32. */
	uint32_t (*read32)(const struct device *dev, uint32_t reg);

	/** @brief Write a 32-bit register. See @ref sdhc_standard_write32. */
	void (*write32)(const struct device *dev, uint32_t reg, uint32_t value);

	/** @brief Read a 64-bit register. See @ref sdhc_standard_read64. */
	uint64_t (*read64)(const struct device *dev, uint32_t reg);

	/** @brief Write a 64-bit register. See @ref sdhc_standard_write64. */
	void (*write64)(const struct device *dev, uint32_t reg, uint64_t value);
};
#endif

/**
 * @brief Compile-time configuration for an SDHC standard host controller.
 *
 * Must be the first field of every driver-specific config structure so that
 * the standard host core can safely cast @c dev->config to this type.
 */
struct sdhc_standard_host_common_config {
	DEVICE_MMIO_NAMED_ROM(sdhc_base);
	/** @brief Device tree properties. */
	struct sdhc_common_config common;
#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
	/** @brief Optional I/O accessor hook table. */
	struct sdhc_standard_host_ops *ops;
#endif
};

/**
 * @brief Runtime data for an SDHC standard host controller.
 *
 * Must be the first field of every driver-specific data structure so that
 * the standard host core can safely cast @c dev->data to this type.
 */
struct sdhc_standard_host_common_data {
	DEVICE_MMIO_NAMED_RAM(sdhc_base);
	/** @brief Host properties derived from device tree and hardware capabilities. */
	struct sdhc_host_props props;
	/**
	 * @brief Base clock of the SD clock divider, in Hz.
	 *
	 * Set by the host driver before @ref sdhc_standard_init when the Base
	 * Clock Frequency For SD Clock field of the Capabilities register is zero
	 * or wrong. Leave zero to use the Capabilities register.
	 */
	uint32_t base_clock_hz;
	/**
	 * @brief Timeout clock (TMCLK), in Hz.
	 *
	 * Set by the host driver before @ref sdhc_standard_init when the Timeout
	 * Clock Frequency field of the Capabilities register is zero or wrong.
	 * Leave zero to use the Capabilities register.
	 */
	uint32_t timeout_clock_hz;
	/**
	 * @brief Use the Programmable Clock Mode when the controller supports it.
	 *
	 * Set by the host driver. The frequencies the programmable clock
	 * generator can produce are vendor specific, so the Divided Clock Mode
	 * is used when this is false.
	 */
	bool programmable_clock;
	/**
	 * @brief Memory for the ADMA2 descriptor table, 4-byte aligned.
	 *
	 * Set by the host driver before @ref sdhc_standard_init to transfer data
	 * with ADMA2. Leave NULL to transfer data through the Buffer Data Port.
	 * One descriptor line takes 8 bytes with 32-bit addresses and 12 bytes
	 * with 64-bit addresses, and describes at most 64 KiB.
	 */
	uint8_t *adma2_table;
	/** @brief Size of @ref adma2_table in bytes. */
	size_t adma2_table_size;
	/**
	 * @brief Start a DMA engine outside the controller on the Buffer Data Port.
	 *
	 * Set by the host driver before @ref sdhc_standard_init, together with
	 * @ref ext_dma_stop, when such an engine can take the place of the
	 * accesses to the Buffer Data Port. Called before the command of a data
	 * transfer that does not use ADMA2 is issued. Return 0 when the engine
	 * moves the data; with any other value the data is transferred through
	 * the Buffer Data Port. Leave NULL when there is no such engine.
	 */
	int (*ext_dma_start)(const struct device *dev, struct sdhc_data *data, bool read);
	/**
	 * @brief Stop the DMA engine started by @ref ext_dma_start.
	 *
	 * Called at the end of the data transfer. With @p status 0 the transfer
	 * completed on the controller: wait until @p end for the engine and
	 * return 0 once it moved all the data. With any other value the transfer
	 * failed: stop the engine.
	 */
	int (*ext_dma_stop)(const struct device *dev, k_timepoint_t end, int status);
	/**
	 * @brief Poll the interrupt status instead of using the interrupt line.
	 *
	 * Set by the host driver before @ref sdhc_standard_init when
	 * @ref sdhc_standard_isr is not connected to an interrupt. Card
	 * interrupts, insertion and removal are then not reported.
	 */
	bool polling;
	/** @cond INTERNAL_HIDDEN */
	struct k_mutex lock;
	struct k_sem irq_sem;
	struct k_spinlock irq_lock;
	/* Interrupt status latched by sdhc_standard_isr(), combined layout */
	uint32_t irq_status;
	/* Interrupt status enable shadow, combined layout */
	uint32_t irq_enable;
	sdhc_interrupt_cb_t callback;
	void *callback_user_data;
	int callback_sources;
	/* I/O settings applied to the controller */
	struct sdhc_io io;
	/* ADMA2 is usable */
	bool adma2;
	/* ADMA2 uses 64-bit addresses (12-byte descriptor lines) */
	bool adma2_64;
	/* Tracks if init clocks are needed */
	bool init_clocks_needed;
	/** @endcond */
};

/** @cond INTERNAL_HIDDEN */
#define DEV_CFG(dev)  ((const struct sdhc_standard_host_common_config *)(dev)->config)
#define DEV_DATA(dev) ((struct sdhc_standard_host_common_data *)(dev)->data)
/** @endcond */

/**
 * @brief Initializer fragment for the ops field of
 *        @ref sdhc_standard_host_common_config.
 *
 * @param o Pointer to the @ref sdhc_standard_host_ops instance, or NULL.
 */
#ifdef CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS
#define SDHC_STANDARD_COMMON_CONFIG_OPS_INIT(o) .ops = (o),
#else
#define SDHC_STANDARD_COMMON_CONFIG_OPS_INIT(o)
#endif

/**
 * @brief Initializer for @ref sdhc_standard_host_common_config from a DT node.
 *
 * @param node_id DT node identifier.
 * @param o Pointer to @ref sdhc_standard_host_ops, or NULL if no I/O
 *          overrides are needed. Ignored when
 *          @kconfig{CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS} is disabled.
 */
#define SDHC_STANDARD_COMMON_CONFIG_DT_INIT(node_id, o)                                            \
	{                                                                                          \
		DEVICE_MMIO_NAMED_ROM_INIT(sdhc_base, node_id),                                    \
		.common = SDHC_COMMON_CONFIG_DT_INIT(node_id),                                     \
		SDHC_STANDARD_COMMON_CONFIG_OPS_INIT(o)                                            \
	}

/**
 * @brief Initializer for @ref sdhc_standard_host_common_config from a DT instance.
 *
 * @param n DT instance number.
 * @param o Pointer to @ref sdhc_standard_host_ops, or NULL if no I/O
 *          overrides are needed. Ignored when
 *          @kconfig{CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS} is disabled.
 */
#define SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT(n, o)                                             \
	SDHC_STANDARD_COMMON_CONFIG_DT_INIT(DT_DRV_INST(n), o)

/**
 * @brief Initializer for the register block of the standard host controller.
 *
 * @param _addr Physical address of the standard register set.
 * @param _size Size of the standard register set in bytes.
 */
#ifdef DEVICE_MMIO_IS_IN_RAM
#define SDHC_STANDARD_MMIO_ROM_INIT(_addr, _size) {.phys_addr = (_addr), .size = (_size)}
#else
#define SDHC_STANDARD_MMIO_ROM_INIT(_addr, _size) {.addr = (mm_reg_t)(_addr)}
#endif

/**
 * @brief Initializer for @ref sdhc_standard_host_common_config with an
 *        explicit register block.
 *
 * For controllers whose standard register set is not the first register
 * block of the DT instance, or starts at an offset into it.
 *
 * @param n DT instance number.
 * @param o Pointer to @ref sdhc_standard_host_ops, or NULL if no I/O
 *          overrides are needed. Ignored when
 *          @kconfig{CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS} is disabled.
 * @param _addr Physical address of the standard register set.
 * @param _size Size of the standard register set in bytes.
 */
#define SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT_REG(n, o, _addr, _size) \
	{                                                                 \
		.sdhc_base = SDHC_STANDARD_MMIO_ROM_INIT(_addr, _size),   \
		.common = SDHC_COMMON_CONFIG_DT_INST_INIT(n),           \
		SDHC_STANDARD_COMMON_CONFIG_OPS_INIT(o)                 \
	}

/**
 * @brief Get the CPU-side base address of the host controller register block.
 *
 * Returns the virtual address established by @ref sdhc_standard_host_init.
 * Valid only after initialization is complete.
 *
 * @param dev Pointer to the host controller device.
 * @return Virtual base address of the MMIO register block.
 */
#define SDHC_STANDARD_DEV_MMIO_GET(dev) DEVICE_MMIO_NAMED_GET(dev, sdhc_base)

/**
 * @defgroup sdhc_standard_host_io SDHC Standard Host Low-Level I/O Primitives
 * @{
 *
 * @brief Low-level register I/O primitives for the SDHC standard host controller.
 *
 * @note Prefer the higher-level SDHC APIs (command submission, data transfer,
 * clock/bus-width control, etc.) over these primitives wherever possible.
 * Direct register access bypasses any state tracking maintained by the driver
 * and should only be used when implementing new low-level features or
 * performing platform-specific bring-up and debugging.
 */

/**
 * @brief Read an 8-bit register from the host controller.
 *
 * @param dev Pointer to the standard host device.
 * @param reg  Register offset in bytes from the controller base address.
 *
 * @return The 8-bit value read from the register.
 */
uint8_t sdhc_standard_read8(const struct device *dev, uint32_t reg);

/**
 * @brief Write an 8-bit value to a host controller register.
 *
 * @param dev Pointer to the standard host device.
 * @param reg   Register offset in bytes from the controller base address.
 * @param value Value to write.
 */
void sdhc_standard_write8(const struct device *dev, uint32_t reg, uint8_t value);

/**
 * @brief Read a 16-bit register from the host controller.
 *
 * @param dev Pointer to the standard host device.
 * @param reg  Register offset in bytes from the controller base address.
 *
 * @return The 16-bit value read from the register.
 */
uint16_t sdhc_standard_read16(const struct device *dev, uint32_t reg);

/**
 * @brief Write a 16-bit value to a host controller register.
 *
 * @param dev Pointer to the standard host device.
 * @param reg   Register offset in bytes from the controller base address.
 * @param value Value to write.
 */
void sdhc_standard_write16(const struct device *dev, uint32_t reg, uint16_t value);

/**
 * @brief Read a 32-bit register from the host controller.
 *
 * @param dev Pointer to the standard host device.
 * @param reg  Register offset in bytes from the controller base address.
 *
 * @return The 32-bit value read from the register.
 */
uint32_t sdhc_standard_read32(const struct device *dev, uint32_t reg);

/**
 * @brief Write a 32-bit value to a host controller register.
 *
 * @param dev Pointer to the standard host device.
 * @param reg   Register offset in bytes from the controller base address.
 * @param value Value to write.
 */
void sdhc_standard_write32(const struct device *dev, uint32_t reg, uint32_t value);

/**
 * @brief Read a 64-bit register from the host controller.
 *
 * @param dev Pointer to the standard host device.
 * @param reg  Register offset in bytes from the controller base address.
 *
 * @return The 64-bit value read from the register.
 */
uint64_t sdhc_standard_read64(const struct device *dev, uint32_t reg);

/**
 * @brief Write a 64-bit value to a host controller register.
 *
 * @param dev Pointer to the standard host device.
 * @param reg   Register offset in bytes from the controller base address.
 * @param value Value to write.
 */
void sdhc_standard_write64(const struct device *dev, uint32_t reg, uint64_t value);

/**
 * @}
 */

/**
 * @brief Initialize the SDHC standard capabilities.
 *
 * Reads and parses the hardware capability registers of the standard
 * host controller and populates the capability fields for the device.
 *
 * @param dev Pointer to the host controller device.
 */
void sdhc_standard_capabilities_init(const struct device *dev);

/**
 * @brief Initialize the SDHC standard host controller.
 *
 * Performs the following initialization steps:
 * 1. Maps the controller's MMIO register block into the CPU address space.
 * 2. Populates host properties from the device tree configuration.
 * 3. Reads and parses the hardware capability registers.
 *
 * Must be called from the driver's @c init callback before invoking any
 * other standard host core API.
 *
 * @param dev Pointer to the host controller device.
 */
void sdhc_standard_host_init(const struct device *dev);

/**
 * @defgroup sdhc_standard_sequences SDHC Standard Host Sequences
 * @{
 *
 * @brief Building blocks of the SDHC API, one per sequence of the SD Host
 * Controller Standard Specification.
 *
 * Host drivers that need to deviate from the standard for one step can
 * compose these instead of using the complete @ref sdhc_standard_api
 * functions. Unless stated otherwise they do not take the host lock and are
 * not safe to call while a request is running.
 */

/**
 * @brief Run software resets and wait for their completion.
 *
 * Software Reset For All clears the I/O settings and interrupt enables;
 * call @ref sdhc_standard_init to reset the whole controller.
 *
 * @param dev Pointer to the host controller device.
 * @param mask SDHC_SW_RESET_* bits to set.
 *
 * @retval 0 Resets completed.
 * @retval -ETIMEDOUT The controller did not clear the reset bits.
 */
int sdhc_standard_sw_reset(const struct device *dev, uint8_t mask);

/**
 * @brief Wait until the controller can accept a command.
 *
 * @param dev Pointer to the host controller device.
 * @param mask SDHC_PRESENT_STATE_CMD_INHIBIT and/or
 *             SDHC_PRESENT_STATE_DAT_INHIBIT.
 * @param timeout_ms Time to wait in milliseconds, or SDHC_TIMEOUT_FOREVER.
 *
 * @retval 0 The inhibit bits of @p mask are clear.
 * @retval -EBUSY The inhibit bits were still set after @p timeout_ms.
 */
int sdhc_standard_wait_inhibit(const struct device *dev, uint32_t mask, int timeout_ms);

/**
 * @brief Get the base clock of the SD clock divider.
 *
 * @param dev Pointer to the host controller device.
 *
 * @return Base clock in Hz, zero if neither the host driver nor the
 *         Capabilities register provides it.
 */
uint32_t sdhc_standard_base_clock_get(const struct device *dev);

/**
 * @brief Calculate the clock parameters for a target frequency.
 *
 * Selects the smallest divisor that results in a frequency not above @p hz.
 * The Divided Clock Mode is used: any 10-bit divisor on Version 3.00
 * controllers and later, a power of two on earlier ones. The Programmable
 * Clock Mode is used instead when the host driver selected it and the Clock
 * Multiplier of the Capabilities register is not zero.
 *
 * @param dev Pointer to the host controller device.
 * @param hz Target SD clock frequency in Hz, not zero.
 * @param params SDCLK Frequency Select and Clock Generator Select, as placed
 *               in the Clock Control register.
 *
 * @retval 0 @p params is valid.
 * @retval -ENOTSUP The base clock is unknown, or the largest divisor still
 *                  exceeds @p hz.
 */
int sdhc_standard_clock_params_get(const struct device *dev, uint32_t hz, uint16_t *params);

/**
 * @brief Run the Internal Clock Setup Sequence.
 *
 * Programs the clock parameters, enables the internal clock and the PLL, and
 * waits for both to be stable. The SD clock stays stopped.
 *
 * @param dev Pointer to the host controller device.
 * @param params Clock parameters from @ref sdhc_standard_clock_params_get.
 *
 * @retval 0 The internal clock is stable.
 * @retval -ETIMEDOUT The internal clock did not become stable.
 */
int sdhc_standard_internal_clock_setup(const struct device *dev, uint16_t params);

/**
 * @brief Supply the SD clock to the card.
 *
 * @param dev Pointer to the host controller device.
 */
void sdhc_standard_sd_clock_supply(const struct device *dev);

/**
 * @brief Stop the SD clock, leaving the internal clock running.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 0 The SD clock is stopped.
 * @retval -EBUSY A transaction is executing on the SD bus.
 */
int sdhc_standard_sd_clock_stop(const struct device *dev);

/**
 * @brief Run the SD Clock Frequency Change Sequence and supply the clock.
 *
 * Runs the Internal Clock Setup Sequence instead when the internal clock is
 * not enabled yet.
 *
 * @param dev Pointer to the host controller device.
 * @param hz SD clock frequency in Hz. Zero stops the SD clock.
 *
 * @retval 0 The SD clock runs at or below @p hz.
 * @retval -ENOTSUP The frequency cannot be generated.
 * @retval -EBUSY A transaction is executing on the SD bus.
 * @retval -ETIMEDOUT The internal clock did not become stable.
 */
int sdhc_standard_clock_set(const struct device *dev, uint32_t hz);

/**
 * @brief Select the VDD1 voltage and power on the SD bus.
 *
 * Selects the highest VDD1 voltage of the Capabilities register.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 0 SD bus power is on.
 * @retval -ENOTSUP The controller supports no VDD1 voltage.
 * @retval -EIO The controller did not turn SD bus power on.
 */
int sdhc_standard_power_on(const struct device *dev);

/**
 * @brief Stop the SD clock and power off the SD bus.
 *
 * @param dev Pointer to the host controller device.
 */
void sdhc_standard_power_off(const struct device *dev);

/**
 * @brief Change the data transfer width of the controller.
 *
 * Card interrupts are masked while the width changes.
 *
 * @param dev Pointer to the host controller device.
 * @param width Bus width.
 *
 * @retval 0 The width is applied.
 * @retval -ENOTSUP The controller does not support @p width.
 */
int sdhc_standard_bus_width_set(const struct device *dev, enum sdhc_bus_width width);

/**
 * @brief Program the data timeout counter.
 *
 * Selects the shortest timeout not below @p timeout_ms, or the longest one
 * the controller supports when that is shorter or the timeout clock is
 * unknown.
 *
 * @param dev Pointer to the host controller device.
 * @param timeout_ms Timeout in milliseconds, or SDHC_TIMEOUT_FOREVER for the
 *                   longest one.
 */
void sdhc_standard_data_timeout_set(const struct device *dev, int timeout_ms);

/**
 * @brief Run the host part of the Signal Voltage Switch Procedure.
 *
 * Stops the SD clock, switches the signal voltage, waits 5 ms for the
 * regulator and supplies the SD clock again if it was running. The caller
 * issues CMD11 before and checks the DAT lines before and after.
 *
 * @param dev Pointer to the host controller device.
 * @param voltage Signal voltage. SD_VOL_3_0_V selects 3.3 V signaling.
 *
 * @retval 0 The signal voltage is switched.
 * @retval -ENOTSUP The controller does not support @p voltage.
 * @retval -EBUSY A transaction is executing on the SD bus.
 * @retval -EIO The controller did not switch the signal voltage.
 */
int sdhc_standard_signal_voltage_set(const struct device *dev, enum sd_voltage voltage);

/**
 * @brief Change the bus speed mode of the controller.
 *
 * The SD clock shall be stopped. HS200 and DDR52 select the electrically
 * equivalent SDR104 and DDR50 modes.
 *
 * @param dev Pointer to the host controller device.
 * @param timing Bus speed mode.
 *
 * @retval 0 The bus speed mode is applied.
 * @retval -ENOTSUP The controller does not support @p timing.
 */
int sdhc_standard_timing_set(const struct device *dev, enum sdhc_timing_mode timing);

/**
 * @brief Select the output driver strength for 1.8 V signaling.
 *
 * @param dev Pointer to the host controller device.
 * @param type Driver type.
 *
 * @retval 0 The driver type is applied.
 * @retval -ENOTSUP The controller does not support @p type.
 */
int sdhc_standard_driver_type_set(const struct device *dev, enum sd_driver_type type);

/**
 * @brief Check whether a command is an abort command.
 *
 * @param cmd Command.
 *
 * @retval true CMD12, or CMD52 writing the I/O Abort register of the CCCR.
 * @retval false Any other command.
 */
bool sdhc_standard_is_abort(const struct sdhc_command *cmd);

/**
 * @brief Get the Command register value of a command.
 *
 * Sets Response Type Select, the CRC and index checks, Data Present Select
 * and the abort Command Type. The Command Index is not included; shift the
 * opcode by SDHC_COMMAND_OPCODE_SHIFT.
 *
 * @param cmd Command.
 * @param has_data The command transfers data on the DAT lines.
 * @param flags Command register value.
 *
 * @retval 0 @p flags is valid.
 * @retval -ENOTSUP The response type is not supported.
 */
int sdhc_standard_command_flags(const struct sdhc_command *cmd, bool has_data, uint16_t *flags);

/**
 * @brief Get the response of a completed command from the Response register.
 *
 * A 136-bit response is realigned to include the bits of its CRC field, which
 * the controller does not store, as zeros.
 *
 * @param dev Pointer to the host controller device.
 * @param cmd Completed command; the response is stored in it.
 */
void sdhc_standard_response_read(const struct device *dev, struct sdhc_command *cmd);

/**
 * @brief Read block data from the Buffer Data Port.
 *
 * Buffer Read Enable shall be set in the Present State register.
 *
 * @param dev Pointer to the host controller device.
 * @param buf Buffer for the data.
 * @param len Number of bytes to read, usually the block size.
 */
void sdhc_standard_buffer_read(const struct device *dev, uint8_t *buf, size_t len);

/**
 * @brief Write block data to the Buffer Data Port.
 *
 * Buffer Write Enable shall be set in the Present State register.
 *
 * @param dev Pointer to the host controller device.
 * @param buf Data to write.
 * @param len Number of bytes to write, usually the block size.
 */
void sdhc_standard_buffer_write(const struct device *dev, const uint8_t *buf, size_t len);

/**
 * @brief Issue one SD command and finalize it, with its data transfer.
 *
 * Runs one attempt of the transaction without error recovery. Data is
 * transferred with ADMA2 when the buffer allows it and through the Buffer
 * Data Port otherwise. CMD18 and CMD25 use Auto CMD12.
 *
 * @param dev Pointer to the host controller device.
 * @param cmd Command to issue; the response is stored in it.
 * @param data Data to transfer, or NULL.
 * @param error Error Interrupt Status bits of a failed transaction, zero if
 *              it failed without one.
 *
 * @retval 0 The transaction completed.
 * @retval -EBUSY The controller could not accept the command.
 * @retval -EINVAL The data cannot be transferred by the controller.
 * @retval -ENOTSUP The response type or data format is not supported.
 * @retval -ETIMEDOUT The command or data timed out.
 * @retval -EIO The controller reported another error.
 */
int sdhc_standard_transfer(const struct device *dev, struct sdhc_command *cmd,
			   struct sdhc_data *data, uint16_t *error);

/**
 * @brief Run the Error Interrupt Recovery sequence.
 *
 * Resets the CMD and DAT circuits that reported errors and checks that the
 * SD bus is usable again. A failed transaction with data is stopped with an
 * abort command first: an I/O abort for CMD53, CMD12 otherwise. A missing
 * response to the abort command is not an error, the card then was not
 * transferring data.
 *
 * @param dev Pointer to the host controller device.
 * @param cmd Command of the failed transaction.
 * @param data Data of the failed transaction, or NULL.
 * @param error Error Interrupt Status bits of the failed transaction.
 *
 * @retval 0 Recoverable error: the next command can be issued.
 * @retval -ETIMEDOUT A software reset did not complete.
 * @retval -EIO Non-recoverable error: the card needs a power cycle and
 *              reinitialization.
 */
int sdhc_standard_error_recovery(const struct device *dev, const struct sdhc_command *cmd,
				 const struct sdhc_data *data, uint16_t error);

/** @} */

/**
 * @defgroup sdhc_standard_api SDHC Standard Host API
 * @{
 *
 * @brief Implementations of the SDHC driver API for controllers that follow
 * the SD Host Controller Standard Specification.
 *
 * The functions match the members of @ref sdhc_driver_api and can be used in
 * the API structure of a host driver directly.
 */

/**
 * @brief Reset and configure the standard host controller.
 *
 * Runs Software Reset For All, reads the capabilities, selects the DMA mode
 * and enables the interrupt statuses used by the core. The register block
 * shall be mapped and the host properties initialized, for example with
 * @ref sdhc_standard_host_init, and the optional fields of
 * @ref sdhc_standard_host_common_data set. Connect @ref sdhc_standard_isr
 * to the controller interrupt unless polling is selected.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 0 The controller is ready.
 * @retval -ETIMEDOUT The software reset did not complete.
 */
int sdhc_standard_init(const struct device *dev);

/**
 * @brief Interrupt service routine of the standard host controller.
 *
 * @param dev Pointer to the host controller device.
 */
void sdhc_standard_isr(const struct device *dev);

/**
 * @brief Reset the command and data circuits of the controller.
 *
 * The I/O settings are kept. See @ref sdhc_hw_reset.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 0 Reset succeeded.
 * @retval -ETIMEDOUT The software reset did not complete.
 */
int sdhc_standard_reset(const struct device *dev);

/**
 * @brief Send a command to the card, with error recovery and retries.
 *
 * See @ref sdhc_request.
 *
 * @param dev Pointer to the host controller device.
 * @param cmd Command to issue; the response is stored in it.
 * @param data Data to transfer, or NULL.
 *
 * @retval 0 The command was sent successfully.
 * @retval -EBUSY The controller could not accept the command.
 * @retval -EINVAL The data cannot be transferred by the controller.
 * @retval -ENOTSUP The response type or data format is not supported.
 * @retval -ETIMEDOUT The command or data timed out.
 * @retval -EIO The controller reported another error.
 */
int sdhc_standard_request(const struct device *dev, struct sdhc_command *cmd,
			  struct sdhc_data *data);

/**
 * @brief Apply I/O settings to the controller.
 *
 * Only settings that differ from the applied ones are changed. Unset (zero)
 * enumeration members are left alone. See @ref sdhc_set_io.
 *
 * @param dev Pointer to the host controller device.
 * @param ios I/O settings.
 *
 * @retval 0 The settings are applied.
 * @retval -ENOTSUP The controller does not support these settings.
 * @retval -EBUSY A transaction is executing on the SD bus.
 * @retval -ETIMEDOUT The internal clock did not become stable.
 * @retval -EIO The controller did not apply the power or signal voltage.
 */
int sdhc_standard_set_io(const struct device *dev, struct sdhc_io *ios);

/**
 * @brief Check the Card Inserted state of the controller.
 *
 * See @ref sdhc_card_present.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 1 A card is present.
 * @retval 0 No card is present.
 */
int sdhc_standard_get_card_present(const struct device *dev);

/**
 * @brief Run the Sampling Clock Tuning Procedure.
 *
 * Issues CMD19, or CMD21 in HS200 timing, until the controller completes
 * tuning. See @ref sdhc_execute_tuning.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 0 Tuning succeeded and the tuned clock samples data.
 * @retval -EBUSY The controller could not accept the tuning command.
 * @retval -ETIMEDOUT Tuning did not complete; the fixed clock samples data.
 * @retval -EIO Tuning failed; the fixed clock samples data.
 */
int sdhc_standard_execute_tuning(const struct device *dev);

/**
 * @brief Check whether the card holds DAT[0] low.
 *
 * See @ref sdhc_card_busy.
 *
 * @param dev Pointer to the host controller device.
 *
 * @retval 1 The card is busy.
 * @retval 0 The card is not busy.
 */
int sdhc_standard_card_busy(const struct device *dev);

/**
 * @brief Get the properties of the controller.
 *
 * A controller that supports 3.3 V or 3.0 V reports 1.8 V support only when
 * it supports a bus speed mode with 1.8 V signaling. See
 * @ref sdhc_get_host_props.
 *
 * @param dev Pointer to the host controller device.
 * @param props Properties to fill.
 *
 * @retval 0 Always.
 */
int sdhc_standard_get_host_props(const struct device *dev, struct sdhc_host_props *props);

/**
 * @brief Enable card interrupt, insertion and removal reporting.
 *
 * Replaces the callback and leaves only @p sources enabled. The card
 * interrupt stays asserted until the card function is serviced, so it is
 * masked when it is reported; call this function again to rearm it. See
 * @ref sdhc_enable_interrupt.
 *
 * @param dev Pointer to the host controller device.
 * @param callback Callback, called from interrupt context.
 * @param sources Bitmask of @ref sdhc_interrupt_source values.
 * @param user_data Argument of the callback.
 *
 * @retval 0 The interrupts are enabled.
 * @retval -EINVAL @p sources or @p callback is invalid.
 * @retval -ENOTSUP The controller interrupt is polled.
 */
int sdhc_standard_enable_interrupt(const struct device *dev, sdhc_interrupt_cb_t callback,
				   int sources, void *user_data);

/**
 * @brief Disable card interrupt, insertion and removal reporting.
 *
 * See @ref sdhc_disable_interrupt.
 *
 * @param dev Pointer to the host controller device.
 * @param sources Bitmask of @ref sdhc_interrupt_source values.
 *
 * @retval 0 The interrupts are disabled.
 * @retval -EINVAL @p sources is invalid.
 */
int sdhc_standard_disable_interrupt(const struct device *dev, int sources);

/** @} */

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_STANDARD_CORE_H_ */
