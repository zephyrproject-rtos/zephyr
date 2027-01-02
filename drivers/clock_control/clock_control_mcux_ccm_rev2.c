/*
 * Copyright 2021,2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_imx_ccm_rev2
#include <errno.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/imx_ccm_rev2.h>
#include <zephyr/sys/util.h>
#include <fsl_clock.h>
#if defined(CONFIG_CLOCK_CONTROL_MCUX_AUDIO_PLL)
#include <zephyr/drivers/clock_control/nxp_imxrt_audio_pll.h>
#endif
#if defined(CONFIG_SOC_MIMX9352) || defined(CONFIG_SOC_MIMX9131)
#include <soc.h>
#endif

#define LOG_LEVEL CONFIG_CLOCK_CONTROL_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(clock_control);

/*
 * SAI clock root rate queries. The i.MX93 DAI case further down handles its
 * own SAI roots, so this one is left out there.
 */
#define MCUX_CCM_SAI_ROOT_RATE                                                     \
	(DT_HAS_COMPAT_STATUS_OKAY(nxp_mcux_i2s) ||                                 \
	 (DT_HAS_COMPAT_STATUS_OKAY(nxp_dai_sai) && !IS_ENABLED(CONFIG_SOC_MIMX9352)))

#if MCUX_CCM_SAI_ROOT_RATE
/*
 * The SAI cases select the clock root with the SAI instance
 * (kCLOCK_Root_Sai1 + instance). Stop the build if the HAL does not
 * define the SAI roots in sequence.
 */
BUILD_ASSERT(kCLOCK_Root_Sai2 == kCLOCK_Root_Sai1 + 1,
	     "SAI clock roots are not consecutive in the HAL");
BUILD_ASSERT(kCLOCK_Root_Sai3 == kCLOCK_Root_Sai1 + 2,
	     "SAI clock roots are not consecutive in the HAL");
#if defined(CONFIG_SOC_SERIES_IMXRT11XX) || defined(CONFIG_SOC_SERIES_IMXRT118X)
BUILD_ASSERT(kCLOCK_Root_Sai4 == kCLOCK_Root_Sai1 + 3,
	     "SAI clock roots are not consecutive in the HAL");
#endif
#endif

#if defined(CONFIG_SOC_SERIES_IMXRT11XX)
/*
 * The RT11xx MCUX clock table maps MIC root mux slot 6 to Audio PLL output.
 * On boards that leave Audio PLL uninitialized, CLOCK_GetRootClockFreq()
 * asserts instead of reporting that the rate is unavailable.
 */
#define RT11XX_MICFIL_NODE            DT_NODELABEL(micfil)
#define RT11XX_MIC_ROOT_AUDIO_PLL_MUX kCLOCK_MIC_ClockRoot_MuxAudioPllOut

static const uint32_t rt11xx_audio_pll_loop_div =
	DT_PHA_BY_NAME_OR(RT11XX_MICFIL_NODE, pll_clocks, lp, value, 0U);
static const uint32_t rt11xx_audio_pll_post_div =
	DT_PHA_BY_NAME_OR(RT11XX_MICFIL_NODE, pll_clocks, pd, value, 0U);
static const uint32_t rt11xx_audio_pll_numerator =
	DT_PHA_BY_NAME_OR(RT11XX_MICFIL_NODE, pll_clocks, num, value, 0U);
static const uint32_t rt11xx_audio_pll_denominator =
	DT_PHA_BY_NAME_OR(RT11XX_MICFIL_NODE, pll_clocks, den, value, 0U);

static bool mcux_ccm_rt11xx_audio_pll_ready(void)
{
	uint32_t reg = ANADIG_PLL->PLL_AUDIO_CTRL;
	uint32_t ready_mask = ANADIG_PLL_PLL_AUDIO_CTRL_PLL_AUDIO_STABLE_MASK |
			      ANADIG_PLL_PLL_AUDIO_CTRL_ENABLE_CLK_MASK;

	return (reg & ready_mask) == ready_mask;
}

static void mcux_ccm_rt11xx_init_audio_pll(void)
{
	static const clock_audio_pll_config_t audio_pll_cfg = {
		.loopDivider = rt11xx_audio_pll_loop_div,
		.postDivider = rt11xx_audio_pll_post_div,
		.numerator = rt11xx_audio_pll_numerator,
		.denominator = rt11xx_audio_pll_denominator,
		.ss = NULL,
		.ssEnable = false,
	};

	CLOCK_InitAudioPll(&audio_pll_cfg);
}

#endif

static int mcux_ccm_on(const struct device *dev, clock_control_subsys_t sub_system)
{
	uint32_t clock_name = (uintptr_t)sub_system;
	uint32_t peripheral, instance;

	peripheral = (clock_name & IMX_CCM_PERIPHERAL_MASK);
	instance = (clock_name & IMX_CCM_INSTANCE_MASK);
	switch (peripheral) {
#if defined(CONFIG_ETH_NXP_ENET) || defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
#if defined(CONFIG_SOC_MIMX9352) || defined(CONFIG_SOC_MIMX9131)
#define ENET1G_CLOCK kCLOCK_Enet1
#else
#define ENET_CLOCK   kCLOCK_Enet
#define ENET1G_CLOCK kCLOCK_Enet_1g
#endif
	case IMX_CCM_ENET_CLK:
#ifdef ENET_CLOCK
		if (clock_name == IMX_CCM_ENET_CLK) {
			CLOCK_EnableClock(ENET_CLOCK);
		} else if (clock_name == IMX_CCM_ENET1G_CLK) {
			CLOCK_EnableClock(ENET1G_CLOCK);
		}
#endif
#if defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
		/* The timestamp clock shares LPCG114 with the MAC. */
		if (clock_name == IMX_CCM_ENET_QOS_CLK ||
		    clock_name == IMX_CCM_ENET_QOS_PTP_CLK) {
			CLOCK_EnableClock(kCLOCK_Enet_Qos);
		}
#endif

		return 0;
#endif
#ifdef CONFIG_I2S_MCUX_SAI
#if defined(CONFIG_SOC_MIMX9352) || defined(CONFIG_SOC_MIMX9131) || defined(CONFIG_SOC_MIMX9111)
	case IMX_CCM_SAI1_CLK:
		CLOCK_EnableClock(kCLOCK_Sai1 + instance);
		return 0;
#endif
#endif
#if defined(CONFIG_SOC_SERIES_IMXRT11XX)
	case IMX_CCM_PDM_CLK:
		CLOCK_EnableClock(kCLOCK_Pdm);
		return 0;
#endif
#if defined(CONFIG_MUX_NXP_XBAR) && defined(CONFIG_SOC_SERIES_IMXRT11XX)
	case IMX_CCM_XBAR1_CLK:
	case IMX_CCM_XBAR2_CLK:
	case IMX_CCM_XBAR3_CLK:
		CLOCK_EnableClock(kCLOCK_Xbar1 + instance);
		return 0;
#endif
#if defined(CONFIG_EQDC_MCUX) && defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_ENC1_CLK:
	case IMX_CCM_ENC2_CLK:
	case IMX_CCM_ENC3_CLK:
	case IMX_CCM_ENC4_CLK:
		CLOCK_EnableClock(kCLOCK_Enc1 + instance);
		return 0;
#endif
#ifdef CONFIG_MEMC_MCUX_FLEXSPI
#ifdef CONFIG_SOC_MIMX9352
	case IMX_CCM_FLEXSPI_CLK:
		CLOCK_EnableClock(kCLOCK_Flexspi1);
		return 0;
#endif
#endif
#if defined(CONFIG_COUNTER_MCUX_TSTMR) && defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_SYSCTR_BASE_CLK:
		CLOCK_EnableClock(kCLOCK_Syscount);
		return 0;
#endif
	default:
		(void)instance;
		return 0;
	}
}

static int mcux_ccm_off(const struct device *dev, clock_control_subsys_t sub_system)
{
	return 0;
}

static int mcux_ccm_get_subsys_rate(const struct device *dev, clock_control_subsys_t sub_system,
				    uint32_t *rate)
{
	uint32_t clock_name = (size_t)sub_system;
	uint32_t clock_root, peripheral, instance;
	/* Only read when the audio PLL driver is built in. */
	__maybe_unused bool sai_root = false;

	peripheral = (clock_name & IMX_CCM_PERIPHERAL_MASK);
	instance = (clock_name & IMX_CCM_INSTANCE_MASK);
	switch (peripheral) {
#ifdef CONFIG_I2C_MCUX_LPI2C
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_LPI2C0102_CLK:
		clock_root = kCLOCK_Root_Lpi2c0102 + instance;
		break;
#else
	case IMX_CCM_LPI2C1_CLK:
		clock_root = kCLOCK_Root_Lpi2c1 + instance;
		break;
#endif
#endif

#ifdef CONFIG_I3C_MCUX
	case IMX_CCM_I3C1_CLK:
	case IMX_CCM_I3C2_CLK:
		clock_root = kCLOCK_Root_I3c1 + instance;
		break;
#endif

#ifdef CONFIG_SPI_NXP_LPSPI
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_LPSPI0102_CLK:
		clock_root = kCLOCK_Root_Lpspi0102 + instance;
		break;
#else
	case IMX_CCM_LPSPI1_CLK:
		clock_root = kCLOCK_Root_Lpspi1 + instance;
		break;
#endif /* CONFIG_SOC_SERIES_IMXRT118X */
#endif /* CONFIG_SPI_NXP_LPSPI */

#ifdef CONFIG_UART_MCUX_LPUART
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_LPUART0102_CLK:
	case IMX_CCM_LPUART0304_CLK:
		clock_root = kCLOCK_Root_Lpuart0102 + instance;
		break;
#else
	case IMX_CCM_LPUART1_CLK:
	case IMX_CCM_LPUART2_CLK:
		clock_root = kCLOCK_Root_Lpuart1 + instance;
		break;
#endif
#endif

#if CONFIG_IMX_USDHC
	case IMX_CCM_USDHC1_CLK:
	case IMX_CCM_USDHC2_CLK:
		clock_root = kCLOCK_Root_Usdhc1 + instance;
		break;
#endif

#ifdef CONFIG_DMA_MCUX_EDMA
	case IMX_CCM_EDMA_CLK:
		clock_root = kCLOCK_Root_Bus;
		break;
	case IMX_CCM_EDMA_LPSR_CLK:
		clock_root = kCLOCK_Root_Bus_Lpsr;
		break;
#endif

#ifdef CONFIG_DMA_MCUX_EDMA_V4
#if !defined(CONFIG_SOC_MIMX9352) && !defined(CONFIG_SOC_MIMX9131) && !defined(CONFIG_SOC_MIMX9111)
	case IMX_CCM_EDMA3_CLK:
		clock_root = kCLOCK_Root_M33;
		break;
	case IMX_CCM_EDMA4_CLK:
		clock_root = kCLOCK_Root_Wakeup_Axi;
		break;
#endif
#endif

#ifdef CONFIG_PWM_MCUX
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_PWM_CLK:
		clock_root = kCLOCK_Root_Bus_Aon;
		break;
#else
	case IMX_CCM_PWM_CLK:
		clock_root = kCLOCK_Root_Bus;
		break;
#endif /* CONFIG_SOC_SERIES_IMXRT118X */
#endif /* CONFIG_PWM_MCUX */

#ifdef CONFIG_CAN_MCUX_FLEXCAN
	case IMX_CCM_CAN1_CLK:
		clock_root = kCLOCK_Root_Can1 + instance;
		break;
#endif

#ifdef CONFIG_COUNTER_MCUX_GPT
	case IMX_CCM_GPT_CLK:
		clock_root = kCLOCK_Root_Gpt1 + instance;
		break;
#endif

#if MCUX_CCM_SAI_ROOT_RATE
	/*
	 * Audio codec drivers read the SAI clock root rate (MCLK), also when
	 * the I2S driver is not built, and the DAI driver reads it too. Thus an
	 * enabled SAI node of either binding is sufficient for this case.
	 *
	 * The switch compares only the peripheral part of the clock name, so
	 * IMX_CCM_SAI1_CLK to IMX_CCM_SAI4_CLK all come here. The instance
	 * selects the root: the SAI roots are consecutive in the HAL.
	 */
	case IMX_CCM_SAI1_CLK:
		clock_root = kCLOCK_Root_Sai1 + instance;
		sai_root = true;
		break;
#endif
#if defined(CONFIG_SOC_SERIES_IMXRT11XX)
	case IMX_CCM_LCDIF_CLK:
		clock_root = kCLOCK_Root_Lcdif;
		break;
	case IMX_CCM_PDM_CLK:
		if (DT_NODE_HAS_PROP(RT11XX_MICFIL_NODE, pll_clocks) &&
		    !mcux_ccm_rt11xx_audio_pll_ready()) {
			mcux_ccm_rt11xx_init_audio_pll();
		}

		if ((CLOCK_GetRootClockMux(kCLOCK_Root_Mic) == RT11XX_MIC_ROOT_AUDIO_PLL_MUX) &&
		    !mcux_ccm_rt11xx_audio_pll_ready()) {
			*rate = 0U;
			return -ENOTSUP;
		}

		*rate = CLOCK_GetRootClockFreq(kCLOCK_Root_Mic);
		return 0;
#endif

#if defined(CONFIG_ETH_NXP_ENET) || defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
	/*
	 * nxp_rt11xx.dtsi defines the ENET clock and PLL IDs in the range
	 * 0x1200 to 0x1205. The switch statement only matches on the
	 * peripheral base (clock_name & IMX_CCM_PERIPHERAL_MASK), so all of
	 * them fall under 0x12xx. IMX_CCM_ENET_CLK therefore covers ENET,
	 * ENET_1G and ENET_QOS, and the specific instance is selected below.
	 */
	case IMX_CCM_ENET_CLK:
#if defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
		if (clock_name == IMX_CCM_ENET_QOS_CLK) {
			/* CSR and AXI are clocked from BUS_CLK_ROOT. */
			clock_root = kCLOCK_Root_Bus;
			break;
		}
		if (clock_name == IMX_CCM_ENET_QOS_PTP_CLK) {
			clock_root = kCLOCK_Root_Enet_Timer3;
			break;
		}

#endif
#if defined(CONFIG_SOC_MIMX9352) || defined(CONFIG_SOC_MIMX9131)
		clock_root = kCLOCK_Root_WakeupAxi;
#elif defined(CONFIG_SOC_SERIES_IMXRT11XX)
		if (clock_name == IMX_CCM_ENET_PLL) {
			clock_root = kCLOCK_Root_Enet_Timer1;
		} else if (clock_name == IMX_CCM_ENET1G_PLL) {
			clock_root = kCLOCK_Root_Enet_Timer2;
		} else {
			clock_root = kCLOCK_Root_Bus;
		}
#else
		clock_root = kCLOCK_Root_Bus;
#endif
		break;
#endif

#if defined(CONFIG_SOC_MIMX9352)
	case IMX_CCM_MEDIA_AXI_CLK:
		clock_root = kCLOCK_Root_MediaAxi;
		break;
	case IMX_CCM_MEDIA_APB_CLK:
		clock_root = kCLOCK_Root_MediaApb;
		break;
	case IMX_CCM_MEDIA_DISP_PIX_CLK:
		clock_root = kCLOCK_Root_MediaDispPix;
		break;
	case IMX_CCM_MEDIA_LDB_CLK:
		clock_root = kCLOCK_Root_MediaLdb;
		break;
	case IMX_CCM_MIPI_PHY_CFG_CLK:
		clock_root = kCLOCK_Root_MipiPhyCfg;
		break;
	case IMX_CCM_CAM_PIX_CLK:
		clock_root = kCLOCK_Root_CamPix;
		break;
#endif

#if defined(CONFIG_SOC_MIMX9352) && defined(CONFIG_DAI_NXP_SAI)
	case IMX_CCM_SAI1_CLK:
	case IMX_CCM_SAI2_CLK:
	case IMX_CCM_SAI3_CLK:
		clock_root = kCLOCK_Root_Sai1 + instance;
		uint32_t mux = CLOCK_GetRootClockMux(clock_root);
		uint32_t divider = CLOCK_GetRootClockDiv(clock_root);

		/* assumption: SAI's SRC is AUDIO_PLL */
		if (mux != 1) {
			return -EINVAL;
		}

		/* assumption: AUDIO_PLL's frequency is 393216000 Hz */
		*rate = 393216000 / divider;

		return 0;
#endif
#if defined(CONFIG_COUNTER_MCUX_TPM) || defined(CONFIG_PWM_MCUX_TPM)
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_TPM_CLK:
		switch (instance) {
		case 0:
			clock_root = kCLOCK_Root_Bus_Aon;
			break;
		case 1:
			clock_root = kCLOCK_Root_Tpm2;
			break;
		case 2:
			clock_root = kCLOCK_Root_Bus_Wakeup;
			break;
		default:
			clock_root = (kCLOCK_Root_Tpm4 + instance - 3);
		}
		break;
#elif defined(CONFIG_SOC_MIMX9352_A55) || defined(CONFIG_SOC_MIMX9352_M33)
	case IMX_CCM_TPM_CLK:
		switch (instance) {
		case 2:
			clock_root = kCLOCK_Root_BusWakeup;
			break;
		default:
			clock_root = kCLOCK_Root_Tpm1 + instance;
		}
		break;
#else
	case IMX_CCM_TPM_CLK:
		clock_root = kCLOCK_Root_Tpm1 + instance;
		break;
#endif
#endif

#ifdef CONFIG_MCUX_FLEXIO
	case IMX_CCM_FLEXIO_CLK:
		clock_root = kCLOCK_Root_Flexio1 + instance;
		break;
#endif

#if defined(CONFIG_PWM_MCUX_QTMR) || defined(CONFIG_COUNTER_MCUX_QTMR)
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_QTMR_CLK:
		clock_root = kCLOCK_Root_Bus_Aon;
		break;
#else
	case IMX_CCM_QTMR1_CLK:
	case IMX_CCM_QTMR2_CLK:
	case IMX_CCM_QTMR3_CLK:
	case IMX_CCM_QTMR4_CLK:
		clock_root = kCLOCK_Root_Bus;
		break;
#endif /* CONFIG_SOC_SERIES_IMXRT118X */
#endif /* CONFIG_PWM_MCUX_QTMR || CONFIG_COUNTER_MCUX_QTMR */

#ifdef CONFIG_MEMC_MCUX_FLEXSPI
	case IMX_CCM_FLEXSPI_CLK:
	case IMX_CCM_FLEXSPI2_CLK:
		clock_root = kCLOCK_Root_Flexspi1 + instance;
		break;
#endif
#ifdef CONFIG_COUNTER_NXP_PIT
	case IMX_CCM_PIT_CLK:
		clock_root = kCLOCK_Root_Bus + instance;
		break;
#endif
#ifdef CONFIG_COUNTER_MCUX_LPIT
#if defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_LPIT_CLK:
		switch (instance) {
		case 0:
			clock_root = kCLOCK_Root_Bus_Aon;
			break;
		case 1:
			clock_root = kCLOCK_Root_Bus_Wakeup;
			break;
		case 2:
			clock_root = kCLOCK_Root_Lpit3;
			break;
		default:
			return -EINVAL;
		}
		break;
#elif defined(CONFIG_SOC_MIMX9352_M33)
	case IMX_CCM_LPIT_CLK:
		switch (instance) {
		case 0:
			clock_root = kCLOCK_Root_BusAon;
			break;
		case 1:
			clock_root = kCLOCK_Root_BusWakeup;
			break;
		default:
			return -EINVAL;
		}
		break;
#endif
#endif
#ifdef CONFIG_ADC_MCUX_LPADC
	case IMX_CCM_LPADC1_CLK:
		clock_root = kCLOCK_Root_Adc1 + instance;
		break;
#endif

#ifdef CONFIG_ADC_NXP_SAR_ADC
	case IMX_CCM_SAR_ADC1_CLK:
		clock_root = kCLOCK_Root_Adc + instance;
		break;
#endif

#if defined(CONFIG_ETH_NXP_IMX_NETC) || defined(CONFIG_MDIO_NXP_IMX_NETC)
	case IMX_CCM_NETC_CLK:
		clock_root = kCLOCK_Root_Netc;
		break;
#endif

#if defined(CONFIG_VIDEO_MCUX_MIPI_CSI2RX)
	case IMX_CCM_MIPI_CSI2RX_ROOT_CLK:
		clock_root = kCLOCK_Root_Csi2;
		break;
	case IMX_CCM_MIPI_CSI2RX_ESC_CLK:
		clock_root = kCLOCK_Root_Csi2_Esc;
		break;
	case IMX_CCM_MIPI_CSI2RX_UI_CLK:
		clock_root = kCLOCK_Root_Csi2_Ui;
		break;
#endif

#ifdef CONFIG_INPUT_MCUX_KPP
	case IMX_CCM_KPP_CLK:
		clock_root = kCLOCK_CpuClk;
		break;
#endif

#if (defined(CONFIG_COUNTER_MCUX_SYSCTR) || defined(CONFIG_COUNTER_MCUX_TSTMR)) &&                 \
	defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_SYSCTR_BASE_CLK:
		*rate = MHZ(24);
		return 0;
	case IMX_CCM_SYSCTR_SLOW_CLK:
#if defined(CONFIG_COUNTER_MCUX_TSTMR_SYSCTR_BACKEND)
		/*
		 * RT1180/RT1189 errata: the SYS_CTR alternate-frequency (slow)
		 * clock path is unreliable for timestamp reads.  Returning an
		 * error here forces the misconfiguration to surface at init time
		 * rather than silently producing inaccurate timestamps.
		 */
		return -ENOTSUP;
#else
		*rate = 32768U;
		return 0;
#endif
#endif /* CONFIG_COUNTER_MCUX_SYSCTR && CONFIG_SOC_SERIES_IMXRT118X */

#if defined(CONFIG_EQDC_MCUX) && defined(CONFIG_SOC_SERIES_IMXRT118X)
	case IMX_CCM_ENC1_CLK:
	case IMX_CCM_ENC2_CLK:
	case IMX_CCM_ENC3_CLK:
	case IMX_CCM_ENC4_CLK:
		clock_root = kCLOCK_Root_Bus_Wakeup;
		break;
#endif

	default:
		return -EINVAL;
	}
#if defined(CONFIG_SOC_MIMX9352) || defined(CONFIG_SOC_MIMX9131) || defined(CONFIG_SOC_MIMX9111)
	*rate = CLOCK_GetIpFreq(clock_root);
#else
#if defined(CONFIG_CLOCK_CONTROL_MCUX_AUDIO_PLL)
	/*
	 * A SAI root is normally fed by the audio PLL, and computing its rate
	 * reads the PLL through the shared analog interface. That access must
	 * not interleave with the audio PLL driver's own: see
	 * nxp_imxrt_audio_pll_lock().
	 */
	if (sai_root) {
		const struct device *audio_pll = DEVICE_DT_GET_ONE(nxp_imxrt_audio_pll);

		nxp_imxrt_audio_pll_lock(audio_pll);
		*rate = CLOCK_GetRootClockFreq(clock_root);
		nxp_imxrt_audio_pll_unlock(audio_pll);
		return 0;
	}
#endif
	*rate = CLOCK_GetRootClockFreq(clock_root);
#endif
	return 0;
}

/*
 * Since this function is used to reclock the FlexSPI when running in
 * XIP, it must be located in RAM when MEMC driver is enabled.
 */
#ifdef CONFIG_MEMC_MCUX_FLEXSPI
#define CCM_SET_FUNC_ATTR __ramfunc
#else
#define CCM_SET_FUNC_ATTR
#endif

static int CCM_SET_FUNC_ATTR mcux_ccm_set_subsys_rate(const struct device *dev,
						      clock_control_subsys_t subsys,
						      clock_control_subsys_rate_t rate)
{
	uint32_t clock_name = (uintptr_t)subsys;
	uint32_t clock_rate = (uintptr_t)rate;

	switch (clock_name) {
	case IMX_CCM_FLEXSPI_CLK:
		__fallthrough;
	case IMX_CCM_FLEXSPI2_CLK:
#if (defined(CONFIG_SOC_SERIES_IMXRT11XX) || defined(CONFIG_SOC_SERIES_IMXRT118X) ||               \
    defined(CONFIG_SOC_MIMX9352)) &&                                                               \
	defined(CONFIG_MEMC_MCUX_FLEXSPI)
		/* The SOC is using the FlexSPI for XIP. Therefore,
		 * the FlexSPI itself must be managed within the function,
		 * which is SOC specific.
		 */
		return flexspi_clock_set_freq(clock_name, clock_rate);
#endif

#if defined(CONFIG_VIDEO_MCUX_MIPI_CSI2RX)
	case IMX_CCM_MIPI_CSI2RX_ROOT_CLK:
		return mipi_csi2rx_clock_set_freq(kCLOCK_Root_Csi2, clock_rate);
	case IMX_CCM_MIPI_CSI2RX_UI_CLK:
		return mipi_csi2rx_clock_set_freq(kCLOCK_Root_Csi2_Ui, clock_rate);
	case IMX_CCM_MIPI_CSI2RX_ESC_CLK:
		return mipi_csi2rx_clock_set_freq(kCLOCK_Root_Csi2_Esc, clock_rate);
#endif

#if defined(CONFIG_SOC_MIMX9352)
	case IMX_CCM_MEDIA_AXI_CLK:
	case IMX_CCM_MEDIA_APB_CLK:
	case IMX_CCM_MEDIA_DISP_PIX_CLK:
	case IMX_CCM_MEDIA_LDB_CLK:
	case IMX_CCM_MIPI_PHY_CFG_CLK:
	case IMX_CCM_CAM_PIX_CLK:
		return common_clock_set_freq(clock_name, (uint32_t)clock_rate);
#endif

#if (defined(CONFIG_SOC_MIMX9352) || defined(CONFIG_SOC_MIMX9131) ||                               \
    defined(CONFIG_SOC_MIMX9111)) &&                                                               \
	defined(CONFIG_I2S_MCUX_SAI)
	case IMX_CCM_SAI1_CLK:
	case IMX_CCM_SAI2_CLK:
	case IMX_CCM_SAI3_CLK: {
		uint32_t clock_root, instance;
		clock_root_config_t saiClkCfg;
		fracn_pll_init_t g_audioPllCfg;
		uint32_t audio_pll_freq;

		instance = (clock_name & IMX_CCM_INSTANCE_MASK);
		clock_root = kCLOCK_Root_Sai1 + instance;

		/*
		 * Select AUDIO_PLL family based on the requested SAI root clock.
		 * The i.MX93 AUDIO_PLL frequency has to be integer-divided down
		 * to the SAI MCLK, so a 48kHz-family MCLK (12.288MHz, 24.576MHz,
		 * ...) requires AUDIO_PLL = 393.216MHz and a 44.1kHz-family MCLK
		 * (11.2896MHz, 22.5792MHz, ...) requires AUDIO_PLL = 361.2672MHz.
		 * Detect which family the caller is asking for by checking
		 * divisibility. Fall back to the 48kHz-family PLL if the rate is
		 * neither.
		 */
#define AUDIO_PLL_FREQ_48K_FAMILY  393216000U   /* 24MHz * (163 + 84/100) / 10 */
#define AUDIO_PLL_FREQ_44K1_FAMILY 361267200U   /* 24MHz * (150 + 66/125) / 10 */

		if ((clock_rate != 0U) &&
		    ((AUDIO_PLL_FREQ_44K1_FAMILY % (uint32_t)clock_rate) == 0U)) {
			audio_pll_freq = AUDIO_PLL_FREQ_44K1_FAMILY;
			g_audioPllCfg.rdiv = 1;
			g_audioPllCfg.mfi  = 150;
			g_audioPllCfg.mfn  = 66;
			g_audioPllCfg.mfd  = 125;
			g_audioPllCfg.odiv = 10;
		} else {
			audio_pll_freq = AUDIO_PLL_FREQ_48K_FAMILY;
			g_audioPllCfg.rdiv = 1;
			g_audioPllCfg.mfi  = 163;
			g_audioPllCfg.mfn  = 84;
			g_audioPllCfg.mfd  = 100;
			g_audioPllCfg.odiv = 10;
		}

		g_clockSourceFreq[kCLOCK_AudioPll1Out] = audio_pll_freq;
		g_clockSourceFreq[kCLOCK_AudioPll1] = audio_pll_freq;

		CLOCK_PllInit(AUDIOPLL, &g_audioPllCfg);

		saiClkCfg.clockOff = false;
		saiClkCfg.mux = 1;
		saiClkCfg.div = (audio_pll_freq + (clock_rate - 1)) / clock_rate;

		CLOCK_SetRootClock(clock_root, &saiClkCfg);

		return 0;
	}
#endif

#if defined(CONFIG_UDC_NXP_EHCI) && defined(CONFIG_SOC_MIMX9352_A55)
	case IMX_CCM_USB_CLK:
	case IMX_CCM_USB_PHY_CLK:
		return common_clock_set_freq(clock_name, (uint32_t)clock_rate);
#endif

		/*
		 * ARM_PLL clocks the Cortex-A cores, so it cannot be reprogrammed while
		 * it clocks them. The SoC layer owns the transition because the step
		 * clock the cores run off in the meantime is SoC specific.
		 */
#if defined(CONFIG_CPU_FREQ_PSTATE_SET_SOC) && DT_NODE_HAS_STATUS(DT_NODELABEL(arm_pll), okay)
	case IMX_CCM_ARM_PLL_CLK:
		return imx9_arm_pll_set_rate(clock_rate);
#endif

	default:
		/* Silence unused variable warning */
		ARG_UNUSED(clock_rate);
		return -ENOTSUP;
	}
}

static DEVICE_API(clock_control, mcux_ccm_driver_api) = {
	.on = mcux_ccm_on,
	.off = mcux_ccm_off,
	.get_rate = mcux_ccm_get_subsys_rate,
	.set_rate = mcux_ccm_set_subsys_rate,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
		      &mcux_ccm_driver_api);
