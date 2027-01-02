/*
 * Copyright 2021-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <soc.h>
#include <zephyr/linker/sections.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/cache.h>
#include <fsl_clock.h>
#include <fsl_gpc.h>
#include <fsl_pmu.h>
#include <fsl_dcdc.h>

LOG_MODULE_REGISTER(soc, CONFIG_SOC_LOG_LEVEL);

#if defined(CONFIG_NXP_IMXRT_BOOT_HEADER) && defined(CONFIG_CPU_CORTEX_M7)
#include <fsl_flexspi_nor_boot.h>
#endif
#include <zephyr/dt-bindings/clock/imx_ccm_rev2.h>
#if defined(CONFIG_SECOND_CORE_MCUX) && defined(CONFIG_CPU_CORTEX_M7)
#include <zephyr_image_info.h>
/* Memcpy macro to copy segments from secondary core image stored in flash
 * to RAM section that secondary core boots from.
 * n is the segment number, as defined in zephyr_image_info.h
 */
#define MEMCPY_SEGMENT(n, _)                                                                       \
	memcpy((uint32_t *)((SEGMENT_LMA_ADDRESS_##n) - ADJUSTED_LMA),                             \
	       (uint32_t *)(SEGMENT_LMA_ADDRESS_##n), (SEGMENT_SIZE_##n))
#endif
#if CONFIG_USB_DC_NXP_EHCI
#include <usb_phy.h>
#include <usb.h>
#endif
#include <zephyr/drivers/misc/flexram/nxp_flexram.h>

#include <cmsis_core.h>

#define DUAL_CORE_MU_ENABLED   (CONFIG_SECOND_CORE_MCUX && CONFIG_IPM && CONFIG_IPM_IMX)
#define ARM_PLL_NODE           DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_imxrt11xx_arm_pll)
#define ARM_PLL_HAS_LOOP_DIV   DT_NODE_HAS_PROP(ARM_PLL_NODE, loop_div)
#define ARM_PLL_HAS_POST_DIV   DT_NODE_HAS_PROP(ARM_PLL_NODE, post_div)
#define ARM_PLL_HAS_CLOCK_DIV  DT_NODE_HAS_PROP(ARM_PLL_NODE, clock_div)
#define ARM_PLL_HAS_CLOCK_MULT DT_NODE_HAS_PROP(ARM_PLL_NODE, clock_mult)

#if ARM_PLL_HAS_CLOCK_MULT
#define ARM_PLL_LOOP_DIV (DT_PROP(ARM_PLL_NODE, clock_mult) * 2)
#else
#define ARM_PLL_LOOP_DIV DT_PROP(ARM_PLL_NODE, loop_div)
#endif

#if ARM_PLL_HAS_CLOCK_DIV
#define ARM_PLL_POST_DIV DT_PROP(ARM_PLL_NODE, clock_div)
#else
#define ARM_PLL_POST_DIV DT_PROP(ARM_PLL_NODE, post_div)
#endif

#define ARM_PLL_POST_DIV_ENUM                                                                      \
	((ARM_PLL_POST_DIV == 1)   ? kCLOCK_PllPostDiv1                                            \
	 : (ARM_PLL_POST_DIV == 2) ? kCLOCK_PllPostDiv2                                            \
	 : (ARM_PLL_POST_DIV == 4) ? kCLOCK_PllPostDiv4                                            \
				   : kCLOCK_PllPostDiv8)

/* Every GPT clock root has the same mux values */
#define GPT_CLOCK_ROOT(node)                                                                       \
	((clock_root_t)(kCLOCK_Root_Gpt1 + (DT_CLOCKS_CELL(node, name) & IMX_CCM_INSTANCE_MASK)))
#define GPT_SET_CLOCK_ROOT(node) CLOCK_SetRootClock(GPT_CLOCK_ROOT(node), &rootCfg);

#if DUAL_CORE_MU_ENABLED
/* Dual core mode is enabled, and messaging unit is present */
#include <fsl_mu.h>
#define BOOT_FLAG 0x1U
#define MU_BASE   (MU_Type *)DT_REG_ADDR(DT_INST(0, nxp_imx_mu))
#endif

#if CONFIG_USB_DC_NXP_EHCI /* USB PHY configuration */
#define BOARD_USB_PHY_D_CAL     (0x07U)
#define BOARD_USB_PHY_TXCAL45DP (0x06U)
#define BOARD_USB_PHY_TXCAL45DM (0x06U)
#endif

static const clock_sys_pll2_config_t sysPll2Config = {
	/* Denominator of spread spectrum */
	.mfd = 268435455,
	/* Spread spectrum parameter */
	.ss = NULL,
	/* Enable spread spectrum or not */
	.ssEnable = false,
};

#if CONFIG_USB_DC_NXP_EHCI
usb_phy_config_struct_t usbPhyConfig = {
	BOARD_USB_PHY_D_CAL,
	BOARD_USB_PHY_TXCAL45DP,
	BOARD_USB_PHY_TXCAL45DM,
};
#endif

#if defined(CONFIG_NXP_IMXRT_BOOT_HEADER) && defined(CONFIG_CPU_CORTEX_M7)
const __imx_boot_data_section BOOT_DATA_T boot_data = {
#ifdef CONFIG_XIP
	.start = CONFIG_FLASH_BASE_ADDRESS,
	.size = (uint32_t)&_flash_used,
#else
	.start = DT_CHOSEN_SRAM_ADDR,
	.size = (uint32_t)&_image_ram_size,
#endif
	.plugin = PLUGIN_FLAG,
	.placeholder = 0xFFFFFFFF,
};

extern char __start[];
const __imx_boot_ivt_section ivt image_vector_table = {
	.hdr = IVT_HEADER,
	.entry = (uint32_t)__start,
	.reserved1 = IVT_RSVD,
#ifdef CONFIG_DEVICE_CONFIGURATION_DATA
	.dcd = (uint32_t)dcd_data,
#else
	.dcd = (uint32_t)NULL,
#endif
	.boot_data = (uint32_t)&boot_data,
	.self = (uint32_t)&image_vector_table,
	.csf = (uint32_t)CSF_ADDRESS,
	.reserved2 = IVT_RSVD,
};
#endif

/**
 * @brief Initialize the system clock
 */
__weak void clock_init(void)
{
	clock_root_config_t rootCfg = {0};

	if (IS_ENABLED(CONFIG_ADJUST_DCDC)) {
		DCDC_SetVDD1P0BuckModeTargetVoltage(DCDC, kDCDC_1P0BuckTarget1P15V);
	}

/*
 * Enable Forward Body Biasing on SoCs supporting it (the RT1160 does
 * not have FBB on the CM7 core)
 */
#if defined(CONFIG_SOC_MIMXRT1176_CM4) || defined(CONFIG_SOC_MIMXRT1176_CM7) ||                    \
	defined(CONFIG_SOC_MIMXRT1175_CM4) || defined(CONFIG_SOC_MIMXRT1175_CM7) ||                \
	defined(CONFIG_SOC_IMXRT11XX_SINGLE_CORE)
	/* Check if FBB need to be enabled in OverDrive(OD) mode */
	if (((OCOTP->FUSEN[7].FUSE & 0x10U) >> 4U) != 1) {
		PMU_EnableBodyBias(ANADIG_PMU, kPMU_FBB_CM7, true);
	} else {
		PMU_EnableBodyBias(ANADIG_PMU, kPMU_FBB_CM7, false);
	}
#endif

	if (IS_ENABLED(CONFIG_BYPASS_LDO_LPSR)) {
		PMU_StaticEnableLpsrAnaLdoBypassMode(ANADIG_LDO_SNVS, true);
		PMU_StaticEnableLpsrDigLdoBypassMode(ANADIG_LDO_SNVS, true);
	}

	if (IS_ENABLED(CONFIG_ADJUST_LDO)) {
		pmu_static_lpsr_ana_ldo_config_t lpsrAnaConfig;
		pmu_static_lpsr_dig_config_t lpsrDigConfig;

		if ((ANADIG_LDO_SNVS->PMU_LDO_LPSR_ANA &
		     ANADIG_LDO_SNVS_PMU_LDO_LPSR_ANA_BYPASS_MODE_EN_MASK) == 0UL) {
			PMU_StaticGetLpsrAnaLdoDefaultConfig(&lpsrAnaConfig);
			PMU_StaticLpsrAnaLdoInit(ANADIG_LDO_SNVS, &lpsrAnaConfig);
		}

		if ((ANADIG_LDO_SNVS->PMU_LDO_LPSR_DIG &
		     ANADIG_LDO_SNVS_PMU_LDO_LPSR_DIG_BYPASS_MODE_MASK) == 0UL) {
			PMU_StaticGetLpsrDigLdoDefaultConfig(&lpsrDigConfig);
			lpsrDigConfig.targetVoltage = kPMU_LpsrDigTargetStableVoltage1P117V;
			PMU_StaticLpsrDigLdoInit(ANADIG_LDO_SNVS, &lpsrDigConfig);
		}
	}

	/* PLL LDO shall be enabled first before enable PLLs */

	/* Config CLK_1M */
	CLOCK_OSC_Set1MHzOutputBehavior(kCLOCK_1MHzOutEnableFreeRunning1Mhz);

	/* Init OSC RC 16M */
	ANADIG_OSC->OSC_16M_CTRL |= ANADIG_OSC_OSC_16M_CTRL_EN_IRC4M16M_MASK;

	/* Init OSC RC 400M */
	CLOCK_OSC_EnableOscRc400M();

	/* Init OSC RC 48M */
	CLOCK_OSC_EnableOsc48M(true);
	CLOCK_OSC_EnableOsc48MDiv2(true);

	/* Config OSC 24M */
	ANADIG_OSC->OSC_24M_CTRL |=
		ANADIG_OSC_OSC_24M_CTRL_OSC_EN(1) | ANADIG_OSC_OSC_24M_CTRL_BYPASS_EN(0) |
		ANADIG_OSC_OSC_24M_CTRL_BYPASS_CLK(0) | ANADIG_OSC_OSC_24M_CTRL_LP_EN(1) |
		ANADIG_OSC_OSC_24M_CTRL_OSC_24M_GATE(0);

	/* Wait for 24M OSC to be stable. */
	while (ANADIG_OSC_OSC_24M_CTRL_OSC_24M_STABLE_MASK !=
	       (ANADIG_OSC->OSC_24M_CTRL & ANADIG_OSC_OSC_24M_CTRL_OSC_24M_STABLE_MASK)) {
	}

	rootCfg.div = 1;

#ifdef CONFIG_CPU_CORTEX_M7
	/* Switch both core, M7 Systick and Bus_Lpsr to OscRC48MDiv2 first */
	rootCfg.mux = kCLOCK_M7_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_M7, &rootCfg);

	rootCfg.mux = kCLOCK_M7_SYSTICK_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_M7_Systick, &rootCfg);
#endif

#if CONFIG_CPU_CORTEX_M4
	rootCfg.mux = kCLOCK_M4_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_M4, &rootCfg);

	rootCfg.mux = kCLOCK_BUS_LPSR_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Bus_Lpsr, &rootCfg);
#endif

	/*
	 * If DCD is used, please make sure the clock source of SEMC is not
	 * changed in the following PLL/PFD configuration code.
	 */

	BUILD_ASSERT(ARM_PLL_HAS_LOOP_DIV || ARM_PLL_HAS_CLOCK_MULT,
		     "ARM PLL requires loop-div or deprecated clock-mult");
	BUILD_ASSERT(ARM_PLL_HAS_POST_DIV || ARM_PLL_HAS_CLOCK_DIV,
		     "ARM PLL requires post-div or deprecated clock-div");
	BUILD_ASSERT((ARM_PLL_POST_DIV == 1) || (ARM_PLL_POST_DIV == 2) ||
			     (ARM_PLL_POST_DIV == 4) || (ARM_PLL_POST_DIV == 8),
		     "ARM PLL post divider must be 1, 2, 4, or 8");
	BUILD_ASSERT(ARM_PLL_LOOP_DIV >= 104 && ARM_PLL_LOOP_DIV <= 208,
		     "ARM PLL loop divider must be in range 104-208");

	static const clock_arm_pll_config_t armPllConfig = {
		.postDivider = ARM_PLL_POST_DIV_ENUM,
		.loopDivider = ARM_PLL_LOOP_DIV,
	};

	if (IS_ENABLED(CONFIG_INIT_ARM_PLL)) {
		CLOCK_InitArmPll(&armPllConfig);
	}

	if (IS_ENABLED(CONFIG_ETH_NXP_ENET) || IS_ENABLED(CONFIG_ETH_NXP_DWC_ETHER_QOS)) {
		/* For default clocking, we will only use pll1 for div2 output for enet */
		static const clock_sys_pll1_config_t sysPll1Config = {
			.pllDiv2En = true,
		};
		CLOCK_InitSysPll1(&sysPll1Config);
	} else if (!IS_ENABLED(CONFIG_SECOND_CORE_MCUX)) {
		/* PLL1 not used otherwise, so bypass first then deinit */
		CLOCK_SetPllBypass(kCLOCK_PllSys1, true);
		CLOCK_DeinitSysPll1();
	}

	/* Init Sys Pll2. */
	CLOCK_InitSysPll2(&sysPll2Config);

	/* Init System Pll2 pfd0. */
	CLOCK_InitPfd(kCLOCK_PllSys2, kCLOCK_Pfd0, CONFIG_SYS_PLL2_PFD0_DIV);

	/* Init System Pll2 pfd1. */
	CLOCK_InitPfd(kCLOCK_PllSys2, kCLOCK_Pfd1, CONFIG_SYS_PLL2_PFD1_DIV);

	/* Init System Pll2 pfd2. */
	CLOCK_InitPfd(kCLOCK_PllSys2, kCLOCK_Pfd2, CONFIG_SYS_PLL2_PFD2_DIV);

	/* Init System Pll2 pfd3. */
	CLOCK_InitPfd(kCLOCK_PllSys2, kCLOCK_Pfd3, CONFIG_SYS_PLL2_PFD3_DIV);

	/* Init Sys Pll3. */
	CLOCK_InitSysPll3();

	/* Init System Pll3 pfd0. */
	CLOCK_InitPfd(kCLOCK_PllSys3, kCLOCK_Pfd0, CONFIG_SYS_PLL3_PFD0_DIV);

	/* Init System Pll3 pfd1. */
	CLOCK_InitPfd(kCLOCK_PllSys3, kCLOCK_Pfd1, CONFIG_SYS_PLL3_PFD1_DIV);

	/* Init System Pll3 pfd2. */
	CLOCK_InitPfd(kCLOCK_PllSys3, kCLOCK_Pfd2, CONFIG_SYS_PLL3_PFD2_DIV);

	/* Init System Pll3 pfd3. */
	CLOCK_InitPfd(kCLOCK_PllSys3, kCLOCK_Pfd3, CONFIG_SYS_PLL3_PFD3_DIV);

	static const clock_video_pll_config_t videoPllConfig = {
		/* PLL Loop divider, valid range for DIV_SELECT divider value: 27 ~ 54. */
		.loopDivider = 41,
		/* Divider after PLL, should only be 1, 2, 4, 8, 16, 32 */
		.postDivider = 0,
		/*
		 * 30 bit numerator of fractional loop divider,
		 * Fout = Fin * ( loopDivider + numerator / denominator )
		 */
		.numerator = 1,
		/*
		 * 30 bit denominator of fractional loop divider,
		 * Fout = Fin * ( loopDivider + numerator / denominator )
		 */
		.denominator = 960000,
		/* Spread spectrum parameter */
		.ss = NULL,
		/* Enable spread spectrum or not */
		.ssEnable = false,
	};

	if (IS_ENABLED(CONFIG_INIT_VIDEO_PLL)) {
		/* Init Video Pll. */
		CLOCK_InitVideoPll(&videoPllConfig);
	}

	/* Module clock root configurations. */

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(micfil))
	/*
	 * MICFIL/PDM clocking on RT11xx:
	 * - MIC root clock (kCLOCK_Root_Mic) feeds PDM_CLK_ROOT
	 * - MIC root mux=Audio PLL OUT, div=16 gives 24.576MHz when Audio PLL=393.216MHz
	 *
	 * Note: This only selects/divides the root. The Audio PLL must be configured
	 * to 393.216MHz elsewhere if you need an exact 24.576MHz root.
	 */
	rootCfg.mux = kCLOCK_MIC_ClockRoot_MuxAudioPllOut; /* mux=6 */
	rootCfg.div = 16;                                  /* div=16 */
	CLOCK_SetRootClock(kCLOCK_Root_Mic, &rootCfg);

#endif

	/* Configure M7 using ARM_PLL_CLK */
#if defined(CONFIG_SOC_MIMXRT1176_CM7) || defined(CONFIG_SOC_MIMXRT1166_CM7) ||                    \
	defined(CONFIG_SOC_MIMXRT1175_CM7) || defined(CONFIG_SOC_IMXRT11XX_SINGLE_CORE)
	rootCfg.mux = kCLOCK_M7_ClockRoot_MuxArmPllOut;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_M7, &rootCfg);
#endif

#if defined(CONFIG_SOC_MIMXRT1166_CM4)
	/* Configure M4 using SYS_PLL3_CLK */
	rootCfg.mux = kCLOCK_M4_ClockRoot_MuxSysPll3Out;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_M4, &rootCfg);
#elif defined(CONFIG_SOC_MIMXRT1176_CM4) || defined(CONFIG_SOC_MIMXRT1175_CM4)
	/* Configure M4 using SYS_PLL3_CLK_PFD3_CLK */
	rootCfg.mux = kCLOCK_M4_ClockRoot_MuxSysPll3Pfd3;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_M4, &rootCfg);
#endif

#if defined(CONFIG_SOC_MIMXRT1176_CM7) || defined(CONFIG_SOC_MIMXRT1175_CM7) ||                    \
	defined(CONFIG_SOC_IMXRT11XX_SINGLE_CORE)
	/* Keep root bus clock at default 240M */
	rootCfg.mux = kCLOCK_BUS_ClockRoot_MuxSysPll3Out;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Bus, &rootCfg);
#elif defined(CONFIG_SOC_MIMXRT1166_CM7)
	/* Configure root bus clock at 198M */
	rootCfg.mux = kCLOCK_BUS_ClockRoot_MuxSysPll2Pfd3;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Bus, &rootCfg);
#endif

	/* Configure BUS_LPSR using SYS_PLL3_CLK */
#if defined(CONFIG_SOC_MIMXRT1176_CM4) || defined(CONFIG_SOC_MIMXRT1175_CM4)
	rootCfg.mux = kCLOCK_BUS_LPSR_ClockRoot_MuxSysPll3Out;
	rootCfg.div = 3;
	CLOCK_SetRootClock(kCLOCK_Root_Bus_Lpsr, &rootCfg);
#elif defined(CONFIG_SOC_MIMXRT1166_CM4)
	rootCfg.mux = kCLOCK_BUS_LPSR_ClockRoot_MuxSysPll3Out;
	rootCfg.div = 4;
	CLOCK_SetRootClock(kCLOCK_Root_Bus_Lpsr, &rootCfg);
#elif defined(CONFIG_SOC_MIMXRT1176_CM7) || defined(CONFIG_SOC_MIMXRT1166_CM7) ||                  \
	defined(CONFIG_SOC_MIMXRT1175_CM7) || defined(CONFIG_SOC_IMXRT11XX_SINGLE_CORE)
	rootCfg.mux = kCLOCK_BUS_LPSR_ClockRoot_MuxSysPll3Out;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Bus_Lpsr, &rootCfg);
#endif

	/* Configure CSSYS using OSC_RC_48M_DIV2 */
	rootCfg.mux = kCLOCK_CSSYS_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Cssys, &rootCfg);

	/* Configure CSTRACE using SYS_PLL2_CLK */
	rootCfg.mux = kCLOCK_CSTRACE_ClockRoot_MuxSysPll2Out;
	rootCfg.div = 4;
	CLOCK_SetRootClock(kCLOCK_Root_Cstrace, &rootCfg);

	/* Configure M4_SYSTICK using OSC_RC_48M_DIV2 */
#if defined(CONFIG_SOC_MIMXRT1176_CM4) || defined(CONFIG_SOC_MIMXRT1166_CM4) ||                    \
	defined(CONFIG_SOC_MIMXRT1175_CM4)
	rootCfg.mux = kCLOCK_M4_SYSTICK_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_M4_Systick, &rootCfg);
#endif

	/* Configure M7_SYSTICK using OSC_RC_48M_DIV2 */
#if defined(CONFIG_SOC_MIMXRT1176_CM7) || defined(CONFIG_SOC_MIMXRT1166_CM7) ||                    \
	defined(CONFIG_SOC_MIMXRT1175_CM7) || defined(CONFIG_SOC_IMXRT11XX_SINGLE_CORE)
	rootCfg.mux = kCLOCK_M7_SYSTICK_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 240;
	CLOCK_SetRootClock(kCLOCK_Root_M7_Systick, &rootCfg);
#endif

#ifdef CONFIG_UART_MCUX_LPUART
	/* Configure Lpuart1 using SysPll2*/
	rootCfg.mux = kCLOCK_LPUART1_ClockRoot_MuxSysPll2Out;
	rootCfg.div = 22;
	CLOCK_SetRootClock(kCLOCK_Root_Lpuart1, &rootCfg);

	/* Configure Lpuart2 using SysPll2*/
	rootCfg.mux = kCLOCK_LPUART2_ClockRoot_MuxSysPll2Out;
	rootCfg.div = 22;
	CLOCK_SetRootClock(kCLOCK_Root_Lpuart2, &rootCfg);
#endif

#ifdef CONFIG_MCUX_FLEXIO
	/* Configure flexio1 with oscRC400M */
	rootCfg.mux = kCLOCK_FLEXIO1_ClockRoot_MuxOscRc400M;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Flexio1, &rootCfg);

	/* Configure flexio2 using oscRC400M */
	rootCfg.mux = kCLOCK_FLEXIO2_ClockRoot_MuxOscRc400M;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Flexio2, &rootCfg);
#endif

#ifdef CONFIG_I2C_MCUX_LPI2C
	/* Configure Lpi2c1 using Osc48MDiv2 */
	rootCfg.mux = kCLOCK_LPI2C1_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Lpi2c1, &rootCfg);

	/* Configure Lpi2c5 using Osc48MDiv2 */
	rootCfg.mux = kCLOCK_LPI2C5_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Lpi2c5, &rootCfg);

	/* Configure Lpi2c6 using Osc24M */
	rootCfg.mux = kCLOCK_LPI2C6_ClockRoot_MuxOsc24MOut;
	rootCfg.div = 12;
	CLOCK_SetRootClock(kCLOCK_Root_Lpi2c6, &rootCfg);
#endif

#if CONFIG_ETH_NXP_ENET
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet))
	/* 50 MHz ENET clock */
	rootCfg.mux = kCLOCK_ENET1_ClockRoot_MuxSysPll1Div2;
	rootCfg.div = 10;
	CLOCK_SetRootClock(kCLOCK_Root_Enet1, &rootCfg);
#if CONFIG_ETH_NXP_ENET_RMII_EXT_CLK
	/* Set ENET_REF_CLK as an input driven by PHY */
	IOMUXC_GPR->GPR4 &= ~IOMUXC_GPR_GPR4_ENET_REF_CLK_DIR(0x01U);
	IOMUXC_GPR->GPR4 |= IOMUXC_GPR_GPR4_ENET_TX_CLK_SEL(0x1U);
#else
	/* Set ENET_REF_CLK as an output driven by ENET1_CLK_ROOT */
	IOMUXC_GPR->GPR4 |=
		(IOMUXC_GPR_GPR4_ENET_REF_CLK_DIR(0x01U) | IOMUXC_GPR_GPR4_ENET_TX_CLK_SEL(0x1U));
#endif
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet1g))
	rootCfg.mux = kCLOCK_ENET2_ClockRoot_MuxSysPll1Div2;
#if DT_ENUM_HAS_VALUE(DT_CHILD(DT_NODELABEL(enet1g), ethernet), phy_connection_type, rgmii)
	/* 125 MHz ENET1G clock */
	rootCfg.div = 4;
	CLOCK_SetRootClock(kCLOCK_Root_Enet2, &rootCfg);
	/* Set ENET1G TX_CLK to be driven by ENET2_CLK_ROOT and output on TX_CLK_IO pad */
	IOMUXC_GPR->GPR5 = (IOMUXC_GPR_GPR5_ENET1G_RGMII_EN(0x01U) |
			    (IOMUXC_GPR->GPR5 & ~IOMUXC_GPR_GPR5_ENET1G_TX_CLK_SEL(0x01U)));
	/* Set ENET1G_REF_CLK as an input driven by PHY */
	IOMUXC_GPR->GPR5 &= ~IOMUXC_GPR_GPR5_ENET1G_REF_CLK_DIR(0x01U);
#else
	/*
	 * 50 MHz clock for 10/100Mbit RMII PHY -
	 * operate ENET1G just like ENET peripheral
	 */
	rootCfg.div = 10;
	CLOCK_SetRootClock(kCLOCK_Root_Enet2, &rootCfg);
#if CONFIG_ETH_NXP_ENET_RMII_EXT_CLK
	/* Set ENET1G_REF_CLK as an input driven by PHY */
	IOMUXC_GPR->GPR5 &= ~IOMUXC_GPR_GPR5_ENET1G_REF_CLK_DIR(0x01U);
	IOMUXC_GPR->GPR5 |= IOMUXC_GPR_GPR5_ENET1G_TX_CLK_SEL(0x1U);
#else
	/* Set ENET1G_REF_CLK as an output driven by ENET2_CLK_ROOT */
	IOMUXC_GPR->GPR5 |= (IOMUXC_GPR_GPR5_ENET1G_REF_CLK_DIR(0x01U) |
			     IOMUXC_GPR_GPR5_ENET1G_TX_CLK_SEL(0x1U));
#endif
#endif
#endif
#endif

#if defined(CONFIG_ETH_NXP_DWC_ETHER_QOS) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet_qos))
	BUILD_ASSERT(DT_ENUM_HAS_VALUE(DT_NODELABEL(enet_qos), phy_connection_type, rgmii),
			"RT11xx ENET_QOS: only RGMII is supported");

	/* RGMII needs a 125 MHz reference clock: SysPll1Div2 / 4. */
	rootCfg.mux = kCLOCK_ENET_QOS_ClockRoot_MuxSysPll1Div2;
	rootCfg.div = 4;
	CLOCK_SetRootClock(kCLOCK_Root_Enet_Qos, &rootCfg);

	/* RGMII_EN drives ENET_QOS_CLK_ROOT out on TX_CLK; REF_CLK is RMII-only. */
	IOMUXC_GPR->GPR6 |= IOMUXC_GPR_GPR6_ENET_QOS_CLKGEN_EN_MASK |
				IOMUXC_GPR_GPR6_ENET_QOS_RGMII_EN_MASK;

#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	/* ENET_QOS timestamp clock root, from the devicetree */
	BUILD_ASSERT(DT_PROP(DT_NODELABEL(enet_timer3_root), clock_mux) !=
			     kCLOCK_ENET_TIMER3_ClockRoot_MuxSysPll1Div5,
		     "SYS_PLL1_DIV5 is not enabled, select another ENET_TIMER3 root");
	rootCfg.mux = DT_PROP(DT_NODELABEL(enet_timer3_root), clock_mux);
	rootCfg.div = DT_PROP(DT_NODELABEL(enet_timer3_root), clock_div);
	CLOCK_SetRootClock(kCLOCK_Root_Enet_Timer3, &rootCfg);
#endif
#endif

#if defined(CONFIG_PTP_CLOCK_NXP_ENET)
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet))
	/* enet PTP clock root, from the devicetree (100MHz by default) */
	BUILD_ASSERT(DT_PROP(DT_NODELABEL(enet_timer1_root), clock_mux) !=
			     kCLOCK_ENET_TIMER1_ClockRoot_MuxSysPll1Div5,
		     "SYS_PLL1_DIV5 is not enabled, select another ENET_TIMER1 root");
	rootCfg.mux = DT_PROP(DT_NODELABEL(enet_timer1_root), clock_mux);
	rootCfg.div = DT_PROP(DT_NODELABEL(enet_timer1_root), clock_div);
	CLOCK_SetRootClock(kCLOCK_Root_Enet_Timer1, &rootCfg);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet1g))
	/* enet1g PTP clock root, from the devicetree (100MHz by default) */
	BUILD_ASSERT(DT_PROP(DT_NODELABEL(enet_timer2_root), clock_mux) !=
			     kCLOCK_ENET_TIMER2_ClockRoot_MuxSysPll1Div5,
		     "SYS_PLL1_DIV5 is not enabled, select another ENET_TIMER2 root");
	rootCfg.mux = DT_PROP(DT_NODELABEL(enet_timer2_root), clock_mux);
	rootCfg.div = DT_PROP(DT_NODELABEL(enet_timer2_root), clock_div);
	CLOCK_SetRootClock(kCLOCK_Root_Enet_Timer2, &rootCfg);
#endif
#endif

#ifdef CONFIG_SPI_NXP_LPSPI
#if DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi1), okay)
	/* Configure input clock to be able to reach the datasheet specified baud rate. */
	rootCfg.mux = kCLOCK_LPSPI1_ClockRoot_MuxSysPll3Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Lpspi1, &rootCfg);
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi1), okay) */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi2), okay)
	/* Configure input clock to be able to reach the datasheet specified baud rate. */
	rootCfg.mux = kCLOCK_LPSPI2_ClockRoot_MuxSysPll3Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Lpspi2, &rootCfg);
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi2), okay) */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi3), okay)
	/* Configure input clock to be able to reach the datasheet specified baud rate. */
	rootCfg.mux = kCLOCK_LPSPI3_ClockRoot_MuxSysPll3Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Lpspi3, &rootCfg);
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi3), okay) */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi4), okay)
	/* Configure input clock to be able to reach the datasheet specified baud rate. */
	rootCfg.mux = kCLOCK_LPSPI4_ClockRoot_MuxSysPll3Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Lpspi4, &rootCfg);
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi4), okay) */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi5), okay)
	/* Configure input clock to be able to reach the datasheet specified baud rate. */
	rootCfg.mux = kCLOCK_LPSPI5_ClockRoot_MuxSysPll3Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Lpspi5, &rootCfg);
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi5), okay) */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi6), okay)
	/* Configure input clock to be able to reach the datasheet specified baud rate. */
	rootCfg.mux = kCLOCK_LPSPI6_ClockRoot_MuxSysPll3Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Lpspi6, &rootCfg);
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(lpspi6), okay) */
#endif /* CONFIG_SPI_NXP_LPSPI */

#ifdef CONFIG_VIDEO_MCUX_MIPI_CSI2RX
	/* MIPI CSI-2 Rx connects to CSI via Video Mux */
	CLOCK_EnableClock(kCLOCK_Video_Mux);
	VIDEO_MUX->VID_MUX_CTRL.SET = VIDEO_MUX_VID_MUX_CTRL_CSI_SEL_MASK;

	/* Enable power domain for MIPI CSI-2 */
	PGMC_BPC4->BPC_POWER_CTRL |= (PGMC_BPC_BPC_POWER_CTRL_PSW_ON_SOFT_MASK |
				      PGMC_BPC_BPC_POWER_CTRL_ISO_OFF_SOFT_MASK);
#endif

#ifdef CONFIG_CAN_MCUX_FLEXCAN
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexcan1))
	/* Configure CAN1 using Osc48MDiv2 */
	rootCfg.mux = kCLOCK_CAN1_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Can1, &rootCfg);
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexcan3))
	/* Configure CAN1 using Osc48MDiv2 */
	rootCfg.mux = kCLOCK_CAN3_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Can3, &rootCfg);
#endif
#endif

#if defined(CONFIG_COMPARATOR_MCUX_ACMP) || defined(CONFIG_SENSOR_MCUX_ACMP)
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(acmp1))
	/* Configure ACMP1 using Osc48MDiv2*/
	rootCfg.mux = kCLOCK_ACMP_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Acmp, &rootCfg);
#endif
#endif

#ifdef CONFIG_DISPLAY_MCUX_ELCDIF
	rootCfg.mux = kCLOCK_LCDIF_ClockRoot_MuxSysPll2Out;
	/*
	 * PLL2 is fixed at 528MHz. Use desired panel clock clock to
	 * calculate LCDIF clock.
	 */
	rootCfg.div =
		((SYS_PLL2_FREQ /
		  DT_PROP(DT_CHILD(DT_INST(0, nxp_imx_elcdif), display_timings), clock_frequency)) +
		 1);
	CLOCK_SetRootClock(kCLOCK_Root_Lcdif, &rootCfg);
#endif

#ifdef CONFIG_DISPLAY_MCUX_LCDIFV2
	rootCfg.mux = kCLOCK_LCDIF_ClockRoot_MuxSysPll2Out;
	/*
	 * PLL2 is fixed at 528MHz. Use desired panel clock clock to
	 * calculate LCDIF clock.
	 */
	rootCfg.div =
		((SYS_PLL2_FREQ / DT_PROP(DT_CHILD(DT_INST(0, nxp_imx_lcdifv2), display_timings),
					  clock_frequency)) +
		 1);
	CLOCK_SetRootClock(kCLOCK_Root_Lcdifv2, &rootCfg);
#endif

#ifdef CONFIG_COUNTER_MCUX_GPT
	rootCfg.mux = kCLOCK_GPT1_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Gpt1, &rootCfg);

	/* Count from the 24 MHz crystal oscillator rather than an RC oscillator */
	rootCfg.mux = kCLOCK_GPT2_ClockRoot_MuxOsc24MOut;
	DT_FOREACH_STATUS_OKAY(nxp_imx_gpt, GPT_SET_CLOCK_ROOT)
#endif

#if (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usb1)) && \
	(CONFIG_USB_DC_NXP_EHCI || CONFIG_UDC_NXP_EHCI)) || \
	(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usbh1)) && CONFIG_UHC_NXP_EHCI)
	CLOCK_EnableUsbhs0PhyPllClock(
		kCLOCK_Usb480M, DT_PROP_BY_PHANDLE(DT_NODELABEL(usb1), clocks, clock_frequency));
	CLOCK_EnableUsbhs0Clock(kCLOCK_Usb480M,
				DT_PROP_BY_PHANDLE(DT_NODELABEL(usb1), clocks, clock_frequency));
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usb1)) && CONFIG_USB_DC_NXP_EHCI
	USB_EhciPhyInit(kUSB_ControllerEhci0, CPU_XTAL_CLK_HZ, &usbPhyConfig);
#endif
#endif

#if (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usb2)) && \
	(CONFIG_USB_DC_NXP_EHCI || CONFIG_UDC_NXP_EHCI)) || \
	(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usbh2)) && CONFIG_UHC_NXP_EHCI)
	CLOCK_EnableUsbhs1PhyPllClock(
		kCLOCK_Usb480M, DT_PROP_BY_PHANDLE(DT_NODELABEL(usb2), clocks, clock_frequency));
	CLOCK_EnableUsbhs1Clock(kCLOCK_Usb480M,
				DT_PROP_BY_PHANDLE(DT_NODELABEL(usb2), clocks, clock_frequency));
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usb2)) && CONFIG_USB_DC_NXP_EHCI
	USB_EhciPhyInit(kUSB_ControllerEhci1, CPU_XTAL_CLK_HZ, &usbPhyConfig);
#endif
#endif

#if defined(CONFIG_IMX_USDHC)
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usdhc1))
	/* Configure USDHC1 using  SysPll2Pfd2*/
	rootCfg.mux = kCLOCK_USDHC1_ClockRoot_MuxSysPll2Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Usdhc1, &rootCfg);
	CLOCK_EnableClock(kCLOCK_Usdhc1);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usdhc2))
	/* Configure USDHC2 using  SysPll2Pfd2*/
	rootCfg.mux = kCLOCK_USDHC2_ClockRoot_MuxSysPll2Pfd2;
	rootCfg.div = 2;
	CLOCK_SetRootClock(kCLOCK_Root_Usdhc2, &rootCfg);
	CLOCK_EnableClock(kCLOCK_Usdhc2);
#endif
#endif

/* Never reclock a FlexSPI the image executes in place from */
#define FLEXSPI_IS_XIP(node_id)                                                                    \
	(IS_ENABLED(CONFIG_XIP) &&                                                                 \
	 (CONFIG_FLASH_BASE_ADDRESS >= DT_REG_ADDR_BY_IDX(node_id, 1)) &&                          \
	 (CONFIG_FLASH_BASE_ADDRESS <                                                              \
	  (DT_REG_ADDR_BY_IDX(node_id, 1) + DT_REG_SIZE_BY_IDX(node_id, 1))))

#if !(DT_NODE_HAS_COMPAT(DT_CHOSEN(zephyr_flash_controller), nxp_imx_flexspi_nor)) &&              \
	defined(CONFIG_MEMC_MCUX_FLEXSPI) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexspi)) &&     \
	!FLEXSPI_IS_XIP(DT_NODELABEL(flexspi))
	/* Configure FLEXSPI1 using OSC_RC_48M_DIV2 */
	rootCfg.mux = kCLOCK_FLEXSPI1_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Flexspi1, &rootCfg);
#endif

#if !(DT_NODE_HAS_COMPAT(DT_CHOSEN(zephyr_flash_controller), nxp_imx_flexspi_nor)) &&              \
	defined(CONFIG_MEMC_MCUX_FLEXSPI) && DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexspi2)) &&    \
	!FLEXSPI_IS_XIP(DT_NODELABEL(flexspi2))
	/* Configure FLEXSPI2 using OSC_RC_48M_DIV2 */
	rootCfg.mux = kCLOCK_FLEXSPI2_ClockRoot_MuxOscRc48MDiv2;
	rootCfg.div = 1;
	CLOCK_SetRootClock(kCLOCK_Root_Flexspi2, &rootCfg);
#endif

	/* Keep core clock ungated during WFI */
	CCM->GPR_PRIVATE1_SET = 0x1;
	/* Keep the system clock running so SYSTICK can wake up the system from
	 * wfi.
	 */
	GPC_CM_SetNextCpuMode(GPC_CPU_MODE_CTRL_0, kGPC_RunMode);
	GPC_CM_SetNextCpuMode(GPC_CPU_MODE_CTRL_1, kGPC_RunMode);
	GPC_CM_EnableCpuSleepHold(GPC_CPU_MODE_CTRL_0, false);
	GPC_CM_EnableCpuSleepHold(GPC_CPU_MODE_CTRL_1, false);

#if !defined(CONFIG_PM)
	/* Enable the AHB clock while the CM7 is sleeping to allow debug access
	 * to TCM
	 */
	IOMUXC_GPR->GPR16 |= IOMUXC_GPR_GPR16_CM7_FORCE_HCLK_EN_MASK;
#endif
}

#if CONFIG_I2S_MCUX_SAI
void imxrt_audio_codec_pll_init(uint32_t clock_name, uint32_t clk_src, uint32_t clk_pre_div,
				uint32_t clk_src_div)
{
	ARG_UNUSED(clk_pre_div);

	switch (clock_name) {
	case IMX_CCM_SAI1_CLK:
		CLOCK_SetRootClockMux(kCLOCK_Root_Sai1, clk_src);
		CLOCK_SetRootClockDiv(kCLOCK_Root_Sai1, clk_src_div);
		break;
	case IMX_CCM_SAI2_CLK:
		CLOCK_SetRootClockMux(kCLOCK_Root_Sai2, clk_src);
		CLOCK_SetRootClockDiv(kCLOCK_Root_Sai2, clk_src_div);
		break;
	case IMX_CCM_SAI3_CLK:
		CLOCK_SetRootClockMux(kCLOCK_Root_Sai3, clk_src);
		CLOCK_SetRootClockDiv(kCLOCK_Root_Sai3, clk_src_div);
		break;
	case IMX_CCM_SAI4_CLK:
		CLOCK_SetRootClockMux(kCLOCK_Root_Sai4, clk_src);
		CLOCK_SetRootClockDiv(kCLOCK_Root_Sai4, clk_src_div);
		break;
	default:
		return;
	}
}
#endif

#if CONFIG_MIPI_DSI
void imxrt_pre_init_display_interface(void)
{
	/* elcdif output to MIPI DSI */
	CLOCK_EnableClock(kCLOCK_Video_Mux);
#if CONFIG_DISPLAY_MCUX_ELCDIF
	VIDEO_MUX->VID_MUX_CTRL.CLR = VIDEO_MUX_VID_MUX_CTRL_MIPI_DSI_SEL_MASK;
#elif CONFIG_DISPLAY_MCUX_LCDIFV2
	VIDEO_MUX->VID_MUX_CTRL.SET = VIDEO_MUX_VID_MUX_CTRL_MIPI_DSI_SEL_MASK;
#endif

	/* Power on and isolation off. */
	PGMC_BPC4->BPC_POWER_CTRL |= (PGMC_BPC_BPC_POWER_CTRL_PSW_ON_SOFT_MASK |
				      PGMC_BPC_BPC_POWER_CTRL_ISO_OFF_SOFT_MASK);

	/* Assert MIPI reset. */
	IOMUXC_GPR->GPR62 &= ~(IOMUXC_GPR_GPR62_MIPI_DSI_PCLK_SOFT_RESET_N_MASK |
			       IOMUXC_GPR_GPR62_MIPI_DSI_ESC_SOFT_RESET_N_MASK |
			       IOMUXC_GPR_GPR62_MIPI_DSI_BYTE_SOFT_RESET_N_MASK |
			       IOMUXC_GPR_GPR62_MIPI_DSI_DPI_SOFT_RESET_N_MASK);

	/* setup clock */
	const clock_root_config_t mipiEscClockConfig = {
		.clockOff = false,
		.mux = 4,
		.div = 11,
	};

	CLOCK_SetRootClock(kCLOCK_Root_Mipi_Esc, &mipiEscClockConfig);

	/* TX esc clock */
	const clock_group_config_t mipiEscClockGroupConfig = {
		.clockOff = false,
		.resetDiv = 2,
		.div0 = 2,
	};

	CLOCK_SetGroupConfig(kCLOCK_Group_MipiDsi, &mipiEscClockGroupConfig);

	const clock_root_config_t mipiDphyRefClockConfig = {
		.clockOff = false,
		.mux = 1,
		.div = 1,
	};

	CLOCK_SetRootClock(kCLOCK_Root_Mipi_Ref, &mipiDphyRefClockConfig);

	/* Deassert PCLK and ESC reset. */
	IOMUXC_GPR->GPR62 |= (IOMUXC_GPR_GPR62_MIPI_DSI_PCLK_SOFT_RESET_N_MASK |
			      IOMUXC_GPR_GPR62_MIPI_DSI_ESC_SOFT_RESET_N_MASK);
}

void imxrt_post_init_display_interface(void)
{
	/* deassert BYTE and DBI reset */
	IOMUXC_GPR->GPR62 |= (IOMUXC_GPR_GPR62_MIPI_DSI_BYTE_SOFT_RESET_N_MASK |
			      IOMUXC_GPR_GPR62_MIPI_DSI_DPI_SOFT_RESET_N_MASK);
}

#endif

#if CONFIG_VIDEO_MCUX_MIPI_CSI2RX
int mipi_csi2rx_clock_set_freq(clock_root_t clock_root, uint32_t rate)
{
	clock_root_config_t rootCfg = {0};
	uint32_t freq;
	clock_name_t clk_source;

	switch (clock_root) {
	case kCLOCK_Root_Csi2:
		rootCfg.mux = kCLOCK_CSI2_ClockRoot_MuxSysPll3Out;
		break;
	case kCLOCK_Root_Csi2_Esc:
		rootCfg.mux = kCLOCK_CSI2_ESC_ClockRoot_MuxSysPll3Out;
		break;
	case kCLOCK_Root_Csi2_Ui:
		rootCfg.mux = kCLOCK_CSI2_UI_ClockRoot_MuxSysPll3Out;
		break;
	default:
		return -EINVAL;
	}

	clk_source = CLOCK_GetRootClockSource(clock_root, rootCfg.mux);
	freq = CLOCK_GetFreq(clk_source);
	if (rate > freq) {
		LOG_ERR("Requested rate is higher than the maximum clock frequency");
		return -EINVAL;
	}

	rootCfg.div = (uint32_t)freq / rate;
	CLOCK_SetRootClock(clock_root, &rootCfg);

	return 0;
}
#endif

/* The boot ROM leaves the AHB read prefetch of the FlexSPI on, and the memc driver doesn't
 * initialise the FlexSPI the image executes in place from, so its ahb-prefetch property isn't
 * applied otherwise. With the prefetch on, a fetch from the flash waits for the prefetch of other
 * data to finish, which stalls the CPU for tens of microseconds, with interrupts held off.
 */
#define FLEXSPI_PREFETCH_OFF(node_id)                                                              \
	(DT_NODE_HAS_STATUS_OKAY(node_id) && FLEXSPI_IS_XIP(node_id) &&                            \
	 !DT_PROP(node_id, ahb_prefetch))

#if FLEXSPI_PREFETCH_OFF(DT_NODELABEL(flexspi)) || FLEXSPI_PREFETCH_OFF(DT_NODELABEL(flexspi2))
/* Runs from RAM, as no instruction can be fetched from the FlexSPI meanwhile */
static __ramfunc void flexspi_ahb_prefetch_off(FLEXSPI_Type *base)
{
	const uint32_t idle = FLEXSPI_STS0_ARBIDLE_MASK | FLEXSPI_STS0_SEQIDLE_MASK;

	__DSB();
	__ISB();

	while ((base->STS0 & idle) != idle) {
	}

	base->AHBCR = (base->AHBCR & ~FLEXSPI_AHBCR_PREFETCHEN_MASK) |
		      FLEXSPI_AHBCR_CLRAHBRXBUF_MASK;

	__DSB();
	__ISB();
}
#endif

/**
 *
 * @brief Perform basic hardware initialization
 *
 * Initialize the interrupt controller device drivers.
 * Also initialize the timer device driver, if required.
 * If dual core operation is enabled, the second core image will be loaded to RAM
 *
 * @return 0
 */

static int imxrt_init(void)
{
#if defined(CONFIG_SECOND_CORE_MCUX) && defined(CONFIG_CPU_CORTEX_M7)
	/**
	 * Copy CM4 core from flash to memory. Note that depending on where the
	 * user decided to store CM4 code, this is likely going to read from the
	 * flexspi while using XIP. Provided we DO NOT WRITE TO THE FLEXSPI,
	 * this operation is safe.
	 *
	 * Note that this copy MUST occur before enabling the M7 caching to
	 * ensure the data is written directly to RAM (since the M4 core will use it)
	 */
	LISTIFY(SEGMENT_NUM, MEMCPY_SEGMENT, (;));
	/* Set the boot address for the second core */
	uint32_t boot_address = (uint32_t)(DT_REG_ADDR(DT_CHOSEN(zephyr_cpu1_region)));
	/* Set VTOR for the CM4 core */
	IOMUXC_LPSR_GPR->GPR0 = IOMUXC_LPSR_GPR_GPR0_CM4_INIT_VTOR_LOW(boot_address >> 3u);
	IOMUXC_LPSR_GPR->GPR1 = IOMUXC_LPSR_GPR_GPR1_CM4_INIT_VTOR_HIGH(boot_address >> 16u);
#endif

#if DUAL_CORE_MU_ENABLED && CONFIG_CPU_CORTEX_M4
	/* Set boot flag in messaging unit to indicate boot to primary core */
	MU_SetFlags(MU_BASE, BOOT_FLAG);
#endif

#if defined(CONFIG_SOC_MIMXRT1176_CM7) || defined(CONFIG_SOC_MIMXRT1166_CM7) ||                    \
	defined(CONFIG_SOC_MIMXRT1175_CM7) || defined(CONFIG_SOC_IMXRT11XX_SINGLE_CORE)
	sys_cache_instr_enable();
	sys_cache_data_enable();
#endif

	/* Initialize system clock */
	clock_init();

#if FLEXSPI_PREFETCH_OFF(DT_NODELABEL(flexspi))
	flexspi_ahb_prefetch_off((FLEXSPI_Type *)DT_REG_ADDR_BY_IDX(DT_NODELABEL(flexspi), 0));
#endif
#if FLEXSPI_PREFETCH_OFF(DT_NODELABEL(flexspi2))
	flexspi_ahb_prefetch_off((FLEXSPI_Type *)DT_REG_ADDR_BY_IDX(DT_NODELABEL(flexspi2), 0));
#endif

#if defined(CONFIG_CPU_CORTEX_M7)
	/* ERR050396
	 * Errata description:
	 *  AXI to AHB conversion for CM7 AHBS port (port to access CM7 to TCM) is by a NIC301
	 *  block, instead of XHB400 block. NIC301 doesn't support sparse write conversion.
	 *  Any AXI to AHB conversion need XHB400, not by NIC. This will result in data corruption
	 *  in case of AXI sparse write reaches the NIC301 ahead of AHBS.
	 * Errata workaround:
	 *  For uSDHC, don't set the bit#1 of IOMUXC_GPR28 (AXI transaction is cacheable), if write
	 *  data to TCM aligned in 4 bytes; No such write access limitation for OCRAM or external
	 *  RAM.
	 *  For ENET, clear CACHE_ENET if TCM is used as the write destination.
	 */
#if defined(CONFIG_IMX_USDHC) && (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usdhc1)) ||                 \
				  DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usdhc2)))
	/* USDHC ERR050396 workaround */
	IOMUXC_GPR->GPR28 &= (~IOMUXC_GPR_GPR28_AWCACHE_USDHC_MASK);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet)) && defined(IOMUXC_GPR_GPR28_CACHE_ENET_MASK)
	/* ENET ERR050396 workaround */
	IOMUXC_GPR->GPR28 &= (~IOMUXC_GPR_GPR28_CACHE_ENET_MASK);
#endif
#endif

	return 0;
}

/*
 * Stack pointer is not set at this point in the early init, but we call C
 * functions from the SOC reset.
 * Set a stack pointer so that C functions will work correctly
 */

#ifdef CONFIG_SOC_RESET_HOOK
__asm__(".global soc_reset_hook\n"
	"soc_reset_hook:\n"
	"ldr r0, =z_main_stack+" STRINGIFY(CONFIG_MAIN_STACK_SIZE)";\n"
								  "msr msp, r0;\n"
								  "b _soc_reset_hook;\n");

void __used _soc_reset_hook(void)
{
#if defined(FLEXRAM_RUNTIME_BANKS_USED)
	/* Configure flexram if not running from RAM */
	flexram_dt_partition();
#endif

	SystemInit();
}
#endif

SYS_INIT(imxrt_init, PRE_KERNEL_1, 0);

#if defined(CONFIG_SECOND_CORE_MCUX) && defined(CONFIG_CPU_CORTEX_M7)
/**
 * @brief Kickoff secondary core.
 *
 * Kick the secondary core out of reset and wait for it to indicate boot. The
 * core image was already copied to RAM (and the boot address was set) in
 * imxrt_init()
 *
 * @return 0
 */
static int second_core_boot(void)
{
	/* Kick CM4 core out of reset */
	SRC->CTRL_M4CORE = SRC_CTRL_M4CORE_SW_RESET_MASK;
	SRC->SCR |= SRC_SCR_BT_RELEASE_M4_MASK;
#if DUAL_CORE_MU_ENABLED
	/* Wait for the secondary core to start up and set boot flag in
	 * imxrt_init
	 */
	while (MU_GetFlags(MU_BASE) != BOOT_FLAG) {
		/* Wait for secondary core to set flag */
	}
#endif
	return 0;
}

SYS_INIT(second_core_boot, PRE_KERNEL_2, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(vsi_gpu_gc355)
static int gpu_init_imxrt11xx(const struct device *dev)
{
	ARG_UNUSED(dev);

	const clock_root_config_t gpu2d_clock_cfg = {
		.clockOff = false,
		.mux      = kCLOCK_GC355_ClockRoot_MuxVideoPllOut,
		.div      = 2,
	};

	CLOCK_SetRootClock(kCLOCK_Root_Gc355, &gpu2d_clock_cfg);
	CLOCK_EnableClock(kCLOCK_Gpu2d);

	return 0;
}

DEVICE_DT_DEFINE(DT_INST(0, vsi_gpu_gc355), gpu_init_imxrt11xx, NULL,
		NULL, NULL, POST_KERNEL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

void gpu_cache_flush_range(void *addr, size_t size)
{
	sys_cache_data_flush_range(addr, size);
}
#endif /* DT_HAS_COMPAT_STATUS_OKAY(vsi_gpu_gc355) */
