/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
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
#define SDHC_PRESENT_STATE_CMD_INHIBIT  BIT(0)
#define SDHC_PRESENT_STATE_DAT_INHIBIT  BIT(1)
#define SDHC_PRESENT_STATE_WRITE_ENABLE BIT(10)
#define SDHC_PRESENT_STATE_READ_ENABLE  BIT(11)
#define SDHC_PRESENT_STATE_DAT0         BIT(20)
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
#define SDHC_POWER_CTRL_BUS_POWER   BIT(0)
#define SDHC_POWER_CTRL_VOLTAGE_330 (7U << 1)
/** @} */

/**
 * @name Clock Control Register Bits
 * @{
 */
#define SDHC_CLOCK_CONTROL_INTERNAL BIT(0)
#define SDHC_CLOCK_CONTROL_STABLE   BIT(1)
#define SDHC_CLOCK_CONTROL_CARD     BIT(2)
#define SDHC_CLOCK_CONTROL_DIV_MASK GENMASK(15, 6)
/** @} */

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
#define SDHC_NORMAL_INT_STAT_CARD              BIT(8)
#define SDHC_NORMAL_INT_STAT_RETUNING_EVENT    BIT(12)
#define SDHC_NORMAL_INT_STAT_ERROR             BIT(15)
/** @} */

/**
 * @name Error Interrupt Status Register Bits
 * @{
 */
#define SDHC_ERROR_INT_STAT_CMD_TIMEOUT  BIT(0)
#define SDHC_ERROR_INT_STAT_CMD_CRC      BIT(1)
#define SDHC_ERROR_INT_STAT_DATA_TIMEOUT BIT(4)
#define SDHC_ERROR_INT_STAT_DATA_CRC     BIT(5)
#define SDHC_ERROR_INT_STAT_AUTO_CMD     BIT(8)
#define SDHC_ERROR_INT_STAT_MASK         GENMASK(15, 0)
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
#define SDHC_COMMAND_CRC   BIT(3)
#define SDHC_COMMAND_INDEX BIT(4)
#define SDHC_COMMAND_DATA  BIT(5)
#define SDHC_COMMAND_ABORT (3U << 6)
/** @} */

/**
 * @name Host Control 2 Register Bits
 * @{
 */
#define SDHC_HOST_CTRL2_UHS_MASK    GENMASK(2, 0)
#define SDHC_HOST_CTRL2_UHS_SDR25   BIT(0)
#define SDHC_HOST_CTRL2_UHS_SDR50   BIT(1)
#define SDHC_HOST_CTRL2_UHS_SDR104  GENMASK(1, 0)
#define SDHC_HOST_CTRL2_V18         BIT(3)
#define SDHC_HOST_CTRL2_EXEC_TUNING BIT(6)
#define SDHC_HOST_CTRL2_TUNED       BIT(7)
#define SDHC_HOST_CTRL2_PRESET      BIT(15)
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
#define SDHC_REG_CAPABILITIES_64BV4_MASK   BIT64(27)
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
 * @name Transfer Mode Register Bits
 * @{
 */
#define SDHC_REG_TRANSFER_MODE_DMAE_MASK   BIT(0)       /**< DMA Enable */
#define SDHC_REG_TRANSFER_MODE_BCE_MASK    BIT(1)       /**< Block Count Enable */
#define SDHC_REG_TRANSFER_MODE_ACEN_MASK   (0x3U << 2)  /**< Auto CMD Enable */
#define SDHC_REG_TRANSFER_MODE_ACEN_CMD12  (0x1U << 2)  /**< Auto CMD12 Enable */
#define SDHC_REG_TRANSFER_MODE_DTDS_MASK   BIT(4)       /**< Data Transfer Direction Select */
#define SDHC_REG_TRANSFER_MODE_MSBS_MASK   BIT(5)       /**< Multi / Single Block Select */
/** @} */

/**
 * @name Command Register Bits
 * @{
 */
#define SDHC_REG_COMMAND_RTS_MASK    0x3U         /**< Response Type Select */
#define SDHC_REG_COMMAND_RTS_NONE    0x0U         /**< No response */
#define SDHC_REG_COMMAND_RTS_136     0x1U         /**< Response length 136 */
#define SDHC_REG_COMMAND_RTS_48      0x2U         /**< Response length 48 */
#define SDHC_REG_COMMAND_RTS_48_BUSY 0x3U         /**< Response length 48, check busy */
#define SDHC_REG_COMMAND_CRCCE_MASK  BIT(3)       /**< Command CRC Check Enable */
#define SDHC_REG_COMMAND_CICE_MASK   BIT(4)       /**< Command Index Check Enable */
#define SDHC_REG_COMMAND_DPS_MASK    BIT(5)       /**< Data Present Select */
#define SDHC_REG_COMMAND_CIDX_MASK   (0x3fU << 8) /**< Command Index */
#define SDHC_REG_COMMAND_CIDX_SHIFT  8
/** @} */

/**
 * @name Present State Register Bits
 * @{
 */
#define SDHC_REG_PRESENT_STATE_CICMD_MASK BIT(0)  /**< Command Inhibit (CMD) */
#define SDHC_REG_PRESENT_STATE_CIDAT_MASK BIT(1)  /**< Command Inhibit (DAT) */
#define SDHC_REG_PRESENT_STATE_CI_MASK    BIT(16) /**< Card Inserted */
#define SDHC_REG_PRESENT_STATE_DAT0_MASK  BIT(20) /**< DAT[0] Line Signal Level */
/** @} */

/**
 * @name Host Control 1 Register Bits
 * @{
 */
#define SDHC_REG_HOST_CTRL1_DTW_MASK         BIT(1)      /**< Data Transfer Width */
#define SDHC_REG_HOST_CTRL1_HSE_MASK         BIT(2)      /**< High Speed Enable */
#define SDHC_REG_HOST_CTRL1_DMASEL_MASK      (0x3U << 3) /**< DMA Select */
#define SDHC_REG_HOST_CTRL1_DMASEL_ADMA2_32  (0x2U << 3) /**< 32-bit address ADMA2 */
#define SDHC_REG_HOST_CTRL1_EDTW_MASK        BIT(5)      /**< Extended Data Transfer Width */
/** @} */

/**
 * @name Power Control Register Bits
 * @{
 */
#define SDHC_REG_POWER_CTRL_BP_MASK   BIT(0)      /**< SD Bus Power */
#define SDHC_REG_POWER_CTRL_BVS_MASK  (0x7U << 1) /**< SD Bus Voltage Select */
#define SDHC_REG_POWER_CTRL_BVS_3_3V  (0x7U << 1) /**< 3.3V */
#define SDHC_REG_POWER_CTRL_BVS_3_0V  (0x6U << 1) /**< 3.0V */
#define SDHC_REG_POWER_CTRL_BVS_1_8V  (0x5U << 1) /**< 1.8V */
/** @} */

/**
 * @name Clock Control Register Bits
 * @{
 */
#define SDHC_REG_CLOCK_CTRL_ICE_MASK     BIT(0)       /**< Internal Clock Enable */
#define SDHC_REG_CLOCK_CTRL_ICS_MASK     BIT(1)       /**< Internal Clock Stable */
#define SDHC_REG_CLOCK_CTRL_SDCE_MASK    BIT(2)       /**< SD Clock Enable */
#define SDHC_REG_CLOCK_CTRL_SDCFSH_MASK  (0x3U << 6)  /**< SDCLK Frequency Select, bits 9:8 */
#define SDHC_REG_CLOCK_CTRL_SDCFSH_SHIFT 6
#define SDHC_REG_CLOCK_CTRL_SDCFSL_MASK  (0xffU << 8) /**< SDCLK Frequency Select, bits 7:0 */
#define SDHC_REG_CLOCK_CTRL_SDCFSL_SHIFT 8
/** @} */

/**
 * @name Timeout Control Register Bits
 * @{
 */
#define SDHC_REG_TIMEOUT_CTRL_DTCV_MASK 0xfU /**< Data Timeout Counter Value */
/** @} */

/**
 * @name Software Reset Register Bits
 * @{
 */
#define SDHC_REG_SW_RESET_SRA_MASK BIT(0) /**< Software Reset For All */
#define SDHC_REG_SW_RESET_SRC_MASK BIT(1) /**< Software Reset For CMD Line */
#define SDHC_REG_SW_RESET_SRD_MASK BIT(2) /**< Software Reset For DAT Line */
/** @} */

/**
 * @name Normal Interrupt Status, Status Enable and Signal Enable Register Bits
 * @{
 */
#define SDHC_REG_NORMAL_INT_CC_MASK   BIT(0)  /**< Command Complete */
#define SDHC_REG_NORMAL_INT_TC_MASK   BIT(1)  /**< Transfer Complete */
#define SDHC_REG_NORMAL_INT_EINT_MASK BIT(15) /**< Error Interrupt (status only) */
/** @} */

/**
 * @name Error Interrupt Status, Status Enable and Signal Enable Register Bits
 * @{
 */
#define SDHC_REG_ERROR_INT_CTE_MASK   BIT(0)  /**< Command Timeout Error */
#define SDHC_REG_ERROR_INT_CCRC_MASK  BIT(1)  /**< Command CRC Error */
#define SDHC_REG_ERROR_INT_CEB_MASK   BIT(2)  /**< Command End Bit Error */
#define SDHC_REG_ERROR_INT_CIE_MASK   BIT(3)  /**< Command Index Error */
#define SDHC_REG_ERROR_INT_DTE_MASK   BIT(4)  /**< Data Timeout Error */
#define SDHC_REG_ERROR_INT_DCRC_MASK  BIT(5)  /**< Data CRC Error */
#define SDHC_REG_ERROR_INT_DEB_MASK   BIT(6)  /**< Data End Bit Error */
#define SDHC_REG_ERROR_INT_CLE_MASK   BIT(7)  /**< Current Limit Error */
#define SDHC_REG_ERROR_INT_ACE_MASK   BIT(8)  /**< Auto CMD Error */
#define SDHC_REG_ERROR_INT_ADMAE_MASK BIT(9)  /**< ADMA Error */
#define SDHC_REG_ERROR_INT_RE_MASK    BIT(11) /**< Response Error */
/** @} */

/**
 * @name Host Control 2 Register Bits
 * @{
 */
#define SDHC_REG_HOST_CTRL2_UMS_MASK   0x7U    /**< UHS Mode Select */
#define SDHC_REG_HOST_CTRL2_UMS_SDR12  0x0U    /**< SDR12 */
#define SDHC_REG_HOST_CTRL2_UMS_SDR25  0x1U    /**< SDR25 */
#define SDHC_REG_HOST_CTRL2_V18SE_MASK BIT(3)  /**< 1.8V Signaling Enable */
#define SDHC_REG_HOST_CTRL2_HV4E_MASK  BIT(12) /**< Host Version 4 Enable */
#define SDHC_REG_HOST_CTRL2_A64_MASK   BIT(13) /**< 64-bit Addressing */
/** @} */

/**
 * @name Maximum Current Capabilities Register Bits
 * @{
 */
#define SDHC_REG_MAX_CURRENT_CAP_MC33_MASK  0xffU         /**< Maximum Current for 3.3V */
#define SDHC_REG_MAX_CURRENT_CAP_MC33_SHIFT 0
#define SDHC_REG_MAX_CURRENT_CAP_MC30_MASK  (0xffU << 8)  /**< Maximum Current for 3.0V */
#define SDHC_REG_MAX_CURRENT_CAP_MC30_SHIFT 8
#define SDHC_REG_MAX_CURRENT_CAP_MC18_MASK  (0xffU << 16) /**< Maximum Current for 1.8V */
#define SDHC_REG_MAX_CURRENT_CAP_MC18_SHIFT 16
/** @} */

/**
 * @name ADMA2 Descriptor Attribute Bits
 * @{
 */
#define SDHC_ADMA2_DESC_VALID    BIT(0)      /**< Valid */
#define SDHC_ADMA2_DESC_END      BIT(1)      /**< End of descriptor table */
#define SDHC_ADMA2_DESC_ACT_TRAN (0x2U << 4) /**< Transfer data of one descriptor line */
/** @} */

/** Maximum data length of one ADMA2 descriptor line, encoded as length 0 */
#define SDHC_ADMA2_DESC_MAX_LEN 65536U

/**
 * @brief ADMA2 descriptor.
 *
 * With CONFIG_SDHC_STANDARD_CORE_ADMA2_64BIT, the 128-bit descriptor of the
 * SD Host Controller Specification version 4.00 with a 64-bit address, used
 * when Host Version 4 Enable and 64-bit Addressing are set in Host Control 2.
 * Otherwise the 64-bit descriptor with a 32-bit address.
 */
struct sdhc_adma2_descriptor {
	/** Attribute bits, see SDHC_ADMA2_DESC_* */
	uint16_t attr;
	/** Data length in bytes, 0 for SDHC_ADMA2_DESC_MAX_LEN */
	uint16_t len;
	/** Data address, bits 31:0 */
	uint32_t addr_low;
#ifdef CONFIG_SDHC_STANDARD_CORE_ADMA2_64BIT
	/** Data address, bits 63:32 */
	uint32_t addr_high;
	/** Reserved, must be zero */
	uint32_t reserved;
#endif
};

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
 * @brief Initializer for @ref sdhc_standard_host_common_config from a DT instance.
 *
 * @param n DT instance number.
 * @param o Pointer to @ref sdhc_standard_host_ops, or NULL if no I/O
 *          overrides are needed. Ignored when
 *          @kconfig{CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS} is disabled.
 */
#define SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT(n, o) \
	{                                                               \
		DEVICE_MMIO_NAMED_ROM_INIT(sdhc_base, DT_DRV_INST(n)),  \
		.common = SDHC_COMMON_CONFIG_DT_INST_INIT(n),           \
		SDHC_STANDARD_COMMON_CONFIG_OPS_INIT(o)                 \
	}

/**
 * @brief Initializer for @ref sdhc_standard_host_common_config from a DT instance
 *        whose standard register block is a named register region.
 *
 * @param n DT instance number.
 * @param name Name of the register region, as listed in reg-names.
 * @param o Pointer to @ref sdhc_standard_host_ops, or NULL if no I/O
 *          overrides are needed. Ignored when
 *          @kconfig{CONFIG_SDHC_STANDARD_CORE_IO_ACCESSORS} is disabled.
 */
#define SDHC_STANDARD_COMMON_CONFIG_DT_INST_INIT_BY_NAME(n, name, o)                     \
	{                                                                                \
		.sdhc_base = Z_DEVICE_MMIO_NAMED_ROM_INITIALIZER(name, DT_DRV_INST(n)),  \
		.common = SDHC_COMMON_CONFIG_DT_INST_INIT(n),                            \
		SDHC_STANDARD_COMMON_CONFIG_OPS_INIT(o)                                  \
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
 * @brief Fill one ADMA2 descriptor line.
 *
 * @param desc Descriptor to fill.
 * @param attr Attribute bits, see SDHC_ADMA2_DESC_*.
 * @param addr Data address.
 * @param len Data length in bytes, 1 to SDHC_ADMA2_DESC_MAX_LEN.
 *
 * @retval 0 Descriptor filled.
 * @retval -EINVAL Length out of range.
 * @retval -EINVAL Data ends above 4 GiB without
 *         CONFIG_SDHC_STANDARD_CORE_ADMA2_64BIT.
 */
int sdhc_standard_adma2_desc_set(struct sdhc_adma2_descriptor *desc, uint16_t attr, uintptr_t addr,
				 uint32_t len);
#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_STANDARD_CORE_H_ */
