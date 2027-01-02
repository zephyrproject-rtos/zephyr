/*
 * Copyright (c) 2025 Advanced Micro Devices, Inc. (AMD)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __XLNX_SDHC_H__
#define __XLNX_SDHC_H__

/*
 * Vendor registers, as offsets into the register block of the controller. The registers of the
 * SD Host Controller Standard Specification are defined in sdhc_standard_core.h.
 */
#define XLNX_SDHC_REG_PHY_CTRL1	0x270U	/* PHY configuration (eMMC 5.1 controller) */
#define XLNX_SDHC_REG_PHY_CTRL2	0x274U	/* PHY and DLL configuration (eMMC 5.1 controller) */
#define XLNX_SDHC_REG_ITAP_DLY	0xF0F8U	/* Input Tap Delay Select (SD 3.0 controller) */
#define XLNX_SDHC_REG_OTAP_DLY	0xF0FCU	/* Output Tap Delay Select (SD 3.0 controller) */

/* Vendor bit of the power control register */
#define XLNX_SDHC_PC_EMMC_HW_RST_MASK	BIT(4)

/* Vendor UHS Mode Select value of the host control2 register, selects HS400 */
#define XLNX_SDHC_UHS_SPEED_MODE_DDR200	5U

/* Vendor bit of the capabilities register: HS400 support, eMMC 5.1 controller with PHY */
#define XLNX_SDHC_SDR400_SUPPORT		63U

/* Fields of the maximum current capabilities register */
#define XLNX_SDHC_3P0_CURRENT_SUPPORT_SHIFT	8U
#define XLNX_SDHC_1P8_CURRENT_SUPPORT_SHIFT	16U
#define XLNX_SDHC_CURRENT_BYTE			0xFFU

/* Bit map for tap delay register */
#define XLNX_SDHC_ITAPCHGWIN	BIT(9)
#define XLNX_SDHC_ITAPDLYENA	BIT(8)

/* Bit map for phy1 register */
#define XLNX_SDHC_PHYREG1_ITAP_DLY_SHIFT	0x1U
#define XLNX_SDHC_PHYREG1_ITAP_EN_MASK		BIT(0)
#define XLNX_SDHC_PHYREG1_STROBE_SEL_SHIFT	16U
#define XLNX_SDHC_PHYREG1_ITAP_CHGWIN_MASK	BIT(6)
#define XLNX_SDHC_PHYREG1_OTAP_EN_MASK		BIT(8)
#define XLNX_SDHC_PHYREG1_OTAP_DLY_SHIFT	0xCU
#define XLNX_SDHC_PHYREG1_ITAP_DLY		0x3EU
#define XLNX_SDHC_PHY_STRB_SEL_SIG		0x0077U
#define XLNX_SDHC_PHYREG1_OTAP_DLY		0xF000U
#define XLNX_SDHC_PHYREG1_STROBE_SEL		0xFF0000U

/* Bit map for phy2 register */
#define XLNX_SDHC_PHYREG2_DLL_EN_MASK		BIT(0)
#define XLNX_SDHC_PHYREG2_DLL_RDY_MASK		BIT(1)
#define XLNX_SDHC_PHYREG2_FREQ_SEL_SHIFT	BIT(2)
#define XLNX_SDHC_PHYREG2_TRIM_ICP_SHIFT	BIT(3)
#define XLNX_SDHC_PHYREG2_DLYTX_SEL_MASK	BIT(16)
#define XLNX_SDHC_PHYREG2_DLYRX_SEL_MASK	BIT(17)
#define XLNX_SDHC_PHYREG2_TRIM_ICP_DEF_VAL	0x8U
#define XLNX_SDHC_PHYREG2_FREQ_SEL		0x70U
#define XLNX_SDHC_PHYREG2_TRIM_ICP		0xF00U

/* Constant tap delay values and mask */
#define XLNX_SDHC_SD_OTAP_DEFAULT_PHASES	{60, 0, 48, 0, 48, 72, 90, 36, 60, 90, 0}
#define XLNX_SDHC_SD_ITAP_DEFAULT_PHASES	{132, 0, 132, 0, 132, 0, 0, 162, 90, 0, 0}
#define XLNX_SDHC_EMMC_OTAP_DEFAULT_PHASES	{113, 0, 0, 0, 0, 0, 0, 0, 113, 79, 45}
#define XLNX_SDHC_EMMC_ITAP_DEFAULT_PHASES	{0, 0, 0, 0, 0, 0, 0, 0, 39, 0, 0}
#define XLNX_SDHC_TIMING_MMC_HS			0U
#define XLNX_SDHC_CLK_PHASES			2U
#define XLNX_SDHC_ITAP				0
#define XLNX_SDHC_OTAP				1
#define XLNX_SDHC_MAX_CLK_PHASE			360U
#define XLNX_SDHC_SD_200HZ_MAX_OTAP		8U
#define XLNX_SDHC_SD_50HZ_MAX_OTAP		30U
#define XLNX_SDHC_SD_100HZ_MAX_OTAP		15U
#define XLNX_SDHC_SD_200HZ_MAX_ITAP		30U
#define XLNX_SDHC_SD_50HZ_MAX_ITAP		120U
#define XLNX_SDHC_SD_100HZ_MAX_ITAP		60U
#define XLNX_SDHC_EMMC_200HZ_MAX_OTAP		32U
#define XLNX_SDHC_EMMC_50HZ_MAX_OTAP		16U
#define XLNX_SDHC_EMMC_50HZ_MAX_ITAP		32U

/* Constant dll clock frequency select */
#define XLNX_SDHC_FREQSEL_200M_170M	0x0U
#define XLNX_SDHC_FREQSEL_170M_140M	0x1U
#define XLNX_SDHC_FREQSEL_140M_110M	0x2U
#define XLNX_SDHC_FREQSEL_110M_80M	0x3U
#define XLNX_SDHC_FREQSEL_80M_50M	0x4U
#define XLNX_SDHC_200_FREQ		200U
#define XLNX_SDHC_170_FREQ		170U
#define XLNX_SDHC_140_FREQ		140U
#define XLNX_SDHC_110_FREQ		110U
#define XLNX_SDHC_80_FREQ		80U

#define XLNX_SDHC_KHZ_TO_MHZ		1000000U

#define XLNX_SDHC_SD_SLOT		0x0U
#define XLNX_SDHC_EMMC_SLOT		0X1U

#endif /* __XLNX_SDHC_H__ */
