/*
 * Copyright 2020-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_lpc_syscon
#include <errno.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/mcux_lpc_syscon_clock.h>
#include <soc.h>
#include <fsl_clock.h>

#define LOG_LEVEL CONFIG_CLOCK_CONTROL_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(clock_control);

#define MCUX_LPC546XX_ENET_RMII_REF_CLK_HZ 50000000U

#if defined(CONFIG_COUNTER_MCUX_CTIMER) || defined(CONFIG_PWM_MCUX_CTIMER)
#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
#define MCUX_LPC_SYSCON_CTIMER_GATE(n) kCLOCK_GateCTIMER##n
#elif defined(CONFIG_SOC_SERIES_LPC55XXX) || defined(CONFIG_SOC_FAMILY_MCXN) ||                    \
	defined(CONFIG_SOC_SERIES_MCXW2XX)
#define MCUX_LPC_SYSCON_CTIMER_GATE(n) kCLOCK_Timer##n
#else
/* LPC54xxx, RW6xx and the i.MX RT5xx/6xx/7xx parts name the same gate Ct32b. */
#define MCUX_LPC_SYSCON_CTIMER_GATE(n) kCLOCK_Ct32b##n
#endif

#define MCUX_LPC_SYSCON_CTIMER_CASE(n)                                                             \
	case MCUX_CTIMER##n##_CLK:                                                                 \
		*gate = MCUX_LPC_SYSCON_CTIMER_GATE(n);                                            \
		return true;

static bool mcux_lpc_syscon_ctimer_gate(uint32_t clock_name, clock_ip_name_t *gate)
{
	switch (clock_name) {
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer0))
		MCUX_LPC_SYSCON_CTIMER_CASE(0)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer1))
		MCUX_LPC_SYSCON_CTIMER_CASE(1)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer2))
		MCUX_LPC_SYSCON_CTIMER_CASE(2)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer3))
		MCUX_LPC_SYSCON_CTIMER_CASE(3)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer4))
		MCUX_LPC_SYSCON_CTIMER_CASE(4)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer5))
		MCUX_LPC_SYSCON_CTIMER_CASE(5)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer6))
		MCUX_LPC_SYSCON_CTIMER_CASE(6)
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer7))
		MCUX_LPC_SYSCON_CTIMER_CASE(7)
#endif
	}

	return false;
}
#endif /* CONFIG_COUNTER_MCUX_CTIMER || CONFIG_PWM_MCUX_CTIMER */

#if defined(CONFIG_PWM_MCUX_SCTIMER) && defined(SCT_CLOCKS)
static const clock_ip_name_t mcux_syscon_sct_clocks[] = SCT_CLOCKS;
#endif

static int mcux_lpc_syscon_clock_control_on(const struct device *dev,
					    clock_control_subsys_t sub_system)
{
#if defined(CONFIG_SOC_SERIES_IMXRT7XX)
	switch ((uint32_t)sub_system) {
	case MCUX_USB0_CLK:
		CLOCK_EnableClock(kCLOCK_Usb0);
		break;
	case MCUX_USB1_CLK:
		CLOCK_EnableClock(kCLOCK_Usb1);
		break;
	case MCUX_USBPHY_REF_CLK:
		CLOCK_EnableClock(kCLOCK_UsbphyRef);
		break;
	case MCUX_EDMA0_CLK:
		CLOCK_EnableClock(kCLOCK_Dma0);
		break;
	case MCUX_EDMA1_CLK:
		CLOCK_EnableClock(kCLOCK_Dma1);
		break;
	case MCUX_ACMP0_CLK:
		CLOCK_EnableClock(kCLOCK_Acmp0);
		break;
	case MCUX_LCDIF_CLK:
		CLOCK_EnableClock(kCLOCK_Lcdif);
		break;
	case MCUX_GPIO0_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio0);
		break;
	case MCUX_GPIO1_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio1);
		break;
	case MCUX_GPIO2_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio2);
		break;
	case MCUX_GPIO3_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio3);
		break;
	case MCUX_GPIO4_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio4);
		break;
	case MCUX_GPIO5_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio5);
		break;
	case MCUX_GPIO6_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio6);
		break;
	case MCUX_GPIO7_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio7);
		break;
	case MCUX_GPIO8_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio8);
		break;
	case MCUX_GPIO9_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio9);
		break;
	case MCUX_GPIO10_CLK:
		CLOCK_EnableClock(kCLOCK_Gpio10);
		break;
	case MCUX_IOCON0_CLK:
		CLOCK_EnableClock(kCLOCK_Iopctl0);
		break;
	case MCUX_IOCON1_CLK:
		CLOCK_EnableClock(kCLOCK_Iopctl1);
		break;
	case MCUX_IOCON2_CLK:
		CLOCK_EnableClock(kCLOCK_Iopctl2);
		break;
	default:
		break;
	}
#endif

#if defined(CONFIG_CAN_NXP_LPC_MCAN)
#if (FSL_FEATURE_SOC_LPC_CAN_COUNT > 1)
	if ((uint32_t)sub_system == MCUX_MCAN_CLK) {
		CLOCK_EnableClock(kCLOCK_Mcan0);
	}
	if ((uint32_t)sub_system == MCUX_MCAN1_CLK) {
		CLOCK_EnableClock(kCLOCK_Mcan1);
	}
#else
	if ((uint32_t)sub_system == MCUX_MCAN_CLK) {
		CLOCK_EnableClock(kCLOCK_Mcan);
	}
#endif
#endif /* defined(CONFIG_CAN_NXP_LPC_MCAN) */
#if defined(CONFIG_COUNTER_NXP_MRT)
	if ((uint32_t)sub_system == MCUX_MRT_CLK) {
#if defined(CONFIG_SOC_FAMILY_LPC) || defined(CONFIG_SOC_SERIES_RW6XX) ||                          \
	defined(CONFIG_SOC_FAMILY_MCXN) || defined(CONFIG_SOC_SERIES_MCXW2XX)
		CLOCK_EnableClock(kCLOCK_Mrt);
#elif defined(CONFIG_SOC_FAMILY_NXP_IMXRT)
		CLOCK_EnableClock(kCLOCK_Mrt0);
#endif
	}
#if defined(CONFIG_SOC_SERIES_RW6XX)
	if ((uint32_t)sub_system == MCUX_FREEMRT_CLK) {
		CLOCK_EnableClock(kCLOCK_FreeMrt);
	}
#endif
#endif /* defined(CONFIG_COUNTER_NXP_MRT) */
#if defined(CONFIG_MIPI_DBI_NXP_LCDIC)
	if ((uint32_t)sub_system == MCUX_LCDIC_CLK) {
		CLOCK_EnableClock(kCLOCK_Lcdic);
	}
#endif

#if defined(CONFIG_CRC_DRIVER_NXP)
	if ((uint32_t)sub_system == MCUX_CRC_CLK) {
		CLOCK_EnableClock(kCLOCK_Crc0);
	}
#endif

#if defined(CONFIG_CRC_DRIVER_NXP_LPC)
	if ((uint32_t)sub_system == MCUX_CRC_CLK) {
		CLOCK_EnableClock(kCLOCK_Crc);
	}
#endif

#if defined(CONFIG_EQDC_MCUX)
	if ((uint32_t)sub_system == MCUX_EQDC_CLK ||
	    (uint32_t)sub_system == MCUX_EQDC0_CLK) {
		CLOCK_EnableClock(kCLOCK_GateQDC0);
	}
#if (defined(FSL_FEATURE_SOC_EQDC_COUNT) && (FSL_FEATURE_SOC_EQDC_COUNT > 1))
	if ((uint32_t)sub_system == MCUX_EQDC1_CLK) {
		CLOCK_EnableClock(kCLOCK_GateQDC1);
	}
#endif /* FSL_FEATURE_SOC_EQDC_COUNT > 1 */
#endif /* CONFIG_EQDC_MCUX */

#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXN) ||                          \
	defined(CONFIG_SOC_FAMILY_MCXL) || defined(CONFIG_SOC_SERIES_IMXRT7XX)
	if ((uint32_t)sub_system == MCUX_FREQME_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
		CLOCK_EnableClock(kCLOCK_GateFREQME);
#elif defined(CONFIG_SOC_FAMILY_MCXN)
		CLOCK_EnableClock(kCLOCK_Freqme);
#else /* CONFIG_SOC_SERIES_IMXRT7XX */
		CLOCK_EnableClock(kCLOCK_Freqme0);
#endif
	}
#endif

#if defined(CONFIG_SOC_FAMILY_MCXN)
	/* Enable the FRO_HF / FRO_12M / external clock outputs via SYSCON
	 * CLOCK_CTRL when they are turned on (the board clock init does not);
	 * these feed the Frequency Measure mux among other consumers.
	 */
	if ((uint32_t)sub_system == MCUX_FRO_HF_CLK) {
		CLOCK_SetupClockCtrl(kCLOCK_FRO_HF_ENA);
	}
	if ((uint32_t)sub_system == MCUX_FRO_12M_CLK) {
		CLOCK_SetupClockCtrl(kCLOCK_FRO12MHZ_ENA);
	}
	if ((uint32_t)sub_system == MCUX_EXT_CLK) {
		CLOCK_SetupClockCtrl(kCLOCK_CLKIN_ENA_FM_USBH_LPT);
	}
#endif

#if defined(CONFIG_SOC_SERIES_IMXRT6XX) || defined(CONFIG_SOC_SERIES_IMXRT5XX) || \
	defined(CONFIG_SOC_SERIES_RW6XX)
	if ((uint32_t)sub_system == MCUX_FREQME_CLK) {
		CLOCK_EnableClock(kCLOCK_Freqme);
	}
#endif

#if defined(CONFIG_SOC_SERIES_MCXW2XX)
	if ((uint32_t)sub_system == MCUX_FRO_1M_CLK) {
		/* Also sets FRO1MHZ_UTICK_ENA, the 1 MHz FRO gate into the
		 * frequency-measure block.
		 */
		CLOCK_Enable1MFRO(true);
	}

	if ((uint32_t)sub_system == MCUX_FRO_HF_FREQM_CLK) {
		SYSCON->CLOCK_CTRL |= SYSCON_CLOCK_CTRL_FRO_HF_FREQM_ENA_MASK;
	}
	if ((uint32_t)sub_system == MCUX_FRO_12M_FREQM_CLK) {
		SYSCON->CLOCK_CTRL |= SYSCON_CLOCK_CTRL_FRO12MHZ_FREQM_ENA_MASK;
	}
	if ((uint32_t)sub_system == MCUX_XTAL32M_FREQM_CLK) {
		SYSCON->CLOCK_CTRL |= SYSCON_CLOCK_CTRL_XTAL32MHZ_FREQM_ENA_MASK;
	}

	/* The frequency-measure block has its own gate (kCLOCK_Freqme) on top of the
	 * analog-control gate; both are needed for FREQ_ME_CTRL.
	 */
	if ((uint32_t)sub_system == MCUX_ANALOG_CTRL_CLK) {
		CLOCK_EnableClock(kCLOCK_AnalogCtrl);
		CLOCK_EnableClock(kCLOCK_Freqme);
	}
#endif

#if defined(CONFIG_PINCTRL_NXP_PORT)
	switch ((uint32_t)sub_system) {
#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
/* PORT0 clock is not controlled by syscon for MCXL family */
#if defined(CONFIG_SOC_FAMILY_MCXA)
	case MCUX_PORT0_CLK:
		CLOCK_EnableClock(kCLOCK_GatePORT0);
		break;
#endif /* defined(CONFIG_SOC_FAMILY_MCXA) */
	case MCUX_PORT1_CLK:
		CLOCK_EnableClock(kCLOCK_GatePORT1);
		break;
	case MCUX_PORT2_CLK:
		CLOCK_EnableClock(kCLOCK_GatePORT2);
		break;
	case MCUX_PORT3_CLK:
		CLOCK_EnableClock(kCLOCK_GatePORT3);
		break;
#if (defined(FSL_FEATURE_SOC_PORT_COUNT) && (FSL_FEATURE_SOC_PORT_COUNT > 4))
	case MCUX_PORT4_CLK:
		CLOCK_EnableClock(kCLOCK_GatePORT4);
		break;
#endif /* defined(FSL_FEATURE_SOC_PORT_COUNT) */
#else
	case MCUX_PORT0_CLK:
		CLOCK_EnableClock(kCLOCK_Port0);
		break;
	case MCUX_PORT1_CLK:
		CLOCK_EnableClock(kCLOCK_Port1);
		break;
	case MCUX_PORT2_CLK:
		CLOCK_EnableClock(kCLOCK_Port2);
		break;
	case MCUX_PORT3_CLK:
		CLOCK_EnableClock(kCLOCK_Port3);
		break;
	case MCUX_PORT4_CLK:
		CLOCK_EnableClock(kCLOCK_Port4);
		break;
#endif /* defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL) */
	default:
		break;
	}
#endif /* defined(CONFIG_PINCTRL_NXP_PORT) */

#if defined(CONFIG_ETH_NXP_ENET_QOS) || defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
	if ((uint32_t)sub_system == MCUX_ENET_QOS_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateENET0);
#elif defined(CONFIG_SOC_SERIES_LPC54XXX)
		CLOCK_EnableClock(kCLOCK_Eth);
#else
		CLOCK_EnableClock(kCLOCK_Enet);
#endif /* defined(CONFIG_PINCTRL_NXP_PORT) */
	}
#endif

#if defined(CONFIG_CAN_MCUX_FLEXCAN)
	switch ((uint32_t)sub_system) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
	case MCUX_FLEXCAN0_CLK:
		CLOCK_EnableClock(kCLOCK_GateFLEXCAN0);
		break;
#if (defined(FSL_FEATURE_SOC_FLEXCAN_COUNT) && (FSL_FEATURE_SOC_FLEXCAN_COUNT > 1))
	case MCUX_FLEXCAN1_CLK:
		CLOCK_EnableClock(kCLOCK_GateFLEXCAN1);
		break;
#endif /* defined(FSL_FEATURE_SOC_FLEXCAN_COUNT) */
#else
	case MCUX_FLEXCAN0_CLK:
		CLOCK_EnableClock(kCLOCK_Flexcan0);
		break;
	case MCUX_FLEXCAN1_CLK:
		CLOCK_EnableClock(kCLOCK_Flexcan1);
		break;
#endif /* defined(CONFIG_SOC_FAMILY_MCXA) */
	default:
		break;
	}
#endif /* defined(CONFIG_CAN_MCUX_FLEXCAN) */

#ifdef CONFIG_ETH_NXP_ENET
	if ((uint32_t)sub_system == MCUX_ENET_CLK) {
#ifdef CONFIG_SOC_SERIES_RW6XX
		CLOCK_EnableClock(kCLOCK_TddrMciEnetClk);
		CLOCK_EnableClock(kCLOCK_EnetIpg);
		CLOCK_EnableClock(kCLOCK_EnetIpgS);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(rtc), okay)
#if defined(CONFIG_SOC_SERIES_IMXRT5XX) || defined(CONFIG_SOC_SERIES_IMXRT6XX)
	CLOCK_EnableOsc32K(true);
#elif CONFIG_SOC_FAMILY_MCXN
/* 0x0 Clock Select Value Set IRTC to use FRO 16K Clk */
#if DT_PROP(DT_NODELABEL(rtc), clock_select) == 0x0
	CLOCK_SetupClk16KClocking(kCLOCK_Clk16KToVbat | kCLOCK_Clk16KToMain);
/* 0x1 Clock Select Value Set IRTC to use Osc 32K Clk */
#elif DT_PROP(DT_NODELABEL(rtc), clock_select) == 0x1
	CLOCK_SetupOsc32KClocking(kCLOCK_Osc32kToVbat | kCLOCK_Osc32kToMain);
#endif /* DT_PROP(DT_NODELABEL(rtc), clock_select) */
	CLOCK_EnableClock(kCLOCK_Rtc0);
#endif /* CONFIG_SOC_FAMILY_MCXN */
#endif /* DT_NODE_HAS_STATUS(DT_NODELABEL(rtc), okay) */

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp0), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP0_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateOPAMP0);
#else
		CLOCK_EnableClock(kCLOCK_Opamp0);
#endif
	}
#endif

#if defined(CONFIG_SOC_SERIES_MCXAXX7)
	if ((uint32_t)sub_system == MCUX_VREF_CLK) {
		CLOCK_EnableClock(kCLOCK_GateVREF0);
	}
#elif defined(CONFIG_SOC_FAMILY_MCXN)
	if ((uint32_t)sub_system == MCUX_VREF_CLK) {
		CLOCK_EnableClock(kCLOCK_Vref);
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp1), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP1_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateOPAMP1);
#else
		CLOCK_EnableClock(kCLOCK_Opamp1);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp2), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP2_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateOPAMP2);
#else
		CLOCK_EnableClock(kCLOCK_Opamp2);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp3), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP3_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateOPAMP3);
#else
		CLOCK_EnableClock(kCLOCK_Opamp3);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(hscmp0))
	if ((uint32_t)sub_system == MCUX_HSCMP0_CLK) {
		CLOCK_EnableClock(kCLOCK_Hscmp0);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(hscmp1))
	if ((uint32_t)sub_system == MCUX_HSCMP1_CLK) {
		CLOCK_EnableClock(kCLOCK_Hscmp1);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(hscmp2))
	if ((uint32_t)sub_system == MCUX_HSCMP2_CLK) {
		CLOCK_EnableClock(kCLOCK_Hscmp2);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(tsi0))
	if ((uint32_t)sub_system == MCUX_TSI_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		/* TSI0's clock mux resets to "NONE" on MCXA; without an explicit
		 * attach, TSI_SelfCapCalibrate() hangs forever waiting for a
		 * scan-complete flag that never comes.
		 */
		CLOCK_AttachClk(kFRO_HF_DIV_to_TSI0);
		CLOCK_SetClockDiv(kCLOCK_DivTSI0, 10);
		CLOCK_EnableClock(kCLOCK_GateTSI0);
#else
		CLOCK_EnableClock(kCLOCK_Tsi);
#endif
	}
#endif

#ifdef CONFIG_SOC_FAMILY_MCXN
#if DT_NODE_HAS_STATUS(DT_NODELABEL(trng), okay)
	if ((uint32_t)sub_system == MCUX_ELS_CLK) {
		CLOCK_EnableClock(kCLOCK_Css);
		SYSCON->REF_CLK_CTRL_SET = SYSCON_REF_CLK_CTRL_SET_TRNG_REFCLK_EN_SET_MASK;
	}
#endif
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(micfil))
#if defined(CONFIG_SOC_SERIES_IMXRT7XX)
	CLOCK_EnableClock(kCLOCK_Pdm);
#else
	CLOCK_EnableClock(kCLOCK_Micfil);
#endif
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sema42))
	if ((uint32_t)sub_system == MCUX_SEMA42_CLK) {
		CLOCK_EnableClock(kCLOCK_Sema42);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sema420))
	if ((uint32_t)sub_system == MCUX_SEMA42_CLK) {
		CLOCK_EnableClock(kCLOCK_Sema420);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sema423))
	if ((uint32_t)sub_system == MCUX_SEMA42_CLK) {
		CLOCK_EnableClock(kCLOCK_Sema423);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(sema424))
	if ((uint32_t)sub_system == MCUX_SEMA42_CLK) {
		CLOCK_EnableClock(kCLOCK_Sema424);
	}
#endif

#ifdef CONFIG_SOC_FAMILY_MCXA
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexio0))
	if ((uint32_t)sub_system == MCUX_FLEXIO0_CLK) {
		CLOCK_EnableClock(kCLOCK_GateFLEXIO0);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(trng))
	if ((uint32_t)sub_system == MCUX_TRNG_CLK) {
		CLOCK_EnableClock(kCLOCK_GateTRNG0);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(espi0))
	if ((uint32_t)sub_system == MCUX_ESPI0_CLK) {
		CLOCK_EnableClock(kCLOCK_GateESPI0);
	}
#endif
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpcmp0))
	if ((uint32_t)sub_system == MCUX_LPCMP0_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateCMP0);
#elif defined(CONFIG_SOC_FAMILY_MCXN)
#else
		CLOCK_EnableClock(kCLOCK_Lpcmp0);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpcmp1))
	if ((uint32_t)sub_system == MCUX_LPCMP1_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateCMP1);
#elif defined(CONFIG_SOC_FAMILY_MCXN)
#else
		CLOCK_EnableClock(kCLOCK_Lpcmp1);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpcmp2))
	if ((uint32_t)sub_system == MCUX_LPCMP2_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateCMP2);
#elif defined(CONFIG_SOC_FAMILY_MCXN)
#else
		CLOCK_EnableClock(kCLOCK_Lpcmp2);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpacmp))
	if ((uint32_t)sub_system == MCUX_LPACMP_CLK) {
		CLOCK_EnableClock(kCLOCK_GateAonLPACMP);
	}
#endif

#if defined(CONFIG_WDT_MCUX_WWDT)
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt0)) || DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt))
	if ((uint32_t)sub_system == MCUX_WWDT0_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
		CLOCK_EnableClock(kCLOCK_GateWWDT0);
#elif defined(CONFIG_SOC_SERIES_MCXW2XX) || defined(CONFIG_SOC_FAMILY_LPC)
		CLOCK_EnableClock(kCLOCK_Wwdt);
#else
		CLOCK_EnableClock(kCLOCK_Wwdt0);
#endif
	}
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt1))
	if ((uint32_t)sub_system == MCUX_WWDT1_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_EnableClock(kCLOCK_GateWWDT1);
#else
		CLOCK_EnableClock(kCLOCK_Wwdt1);
#endif
	}
#endif
#endif /* defined(CONFIG_WDT_MCUX_WWDT) */

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_slcd)
	if ((uint32_t)sub_system == MCUX_SLCD_CLK) {
		CLOCK_EnableClock(kCLOCK_GateSLCD0);
	}
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_powerquad)
	if ((uint32_t)sub_system == MCUX_POWERQUAD_CLK) {
		CLOCK_EnableClock(kCLOCK_PowerQuad);
	}
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_aon_lpadc)
	if ((uint32_t)sub_system == MCUX_AON_LPADC_CLK) {
		CLOCK_EnableClock(kCLOCK_GateAonLPADC);
	}
#endif

#if defined(CONFIG_COUNTER_MCUX_CTIMER) || defined(CONFIG_PWM_MCUX_CTIMER)
	{
		clock_ip_name_t gate;

		if (mcux_lpc_syscon_ctimer_gate((uint32_t)sub_system, &gate)) {
			CLOCK_EnableClock(gate);
		}
	}
#endif

#if defined(CONFIG_PWM_MCUX_SCTIMER) && defined(SCT_CLOCKS)
	if ((uint32_t)sub_system == MCUX_SCTIMER_CLK) {
		CLOCK_EnableClock(mcux_syscon_sct_clocks[0]);
	}
#endif

	return 0;
}

static int mcux_lpc_syscon_clock_control_off(const struct device *dev,
					     clock_control_subsys_t sub_system)
{
#if defined(CONFIG_SOC_SERIES_MCXW2XX)
	if ((uint32_t)sub_system == MCUX_FRO_1M_CLK) {
		CLOCK_Enable1MFRO(false);
	}

	/*
	 * MCUX_ANALOG_CTRL_CLK deliberately has no off path: RM 11.2 states that the
	 * clock to the analog controller module is enabled at boot by the bootloader
	 * and must always remain enabled, and the clock_monitor back-end relies on
	 * that (it never calls clock_control_off() for it).
	 */

	/* Measure-only gates: safe to clear (unlike FRO1MHZ_UTICK_ENA above). */
	if ((uint32_t)sub_system == MCUX_FRO_HF_FREQM_CLK) {
		SYSCON->CLOCK_CTRL &= ~SYSCON_CLOCK_CTRL_FRO_HF_FREQM_ENA_MASK;
	}
	if ((uint32_t)sub_system == MCUX_FRO_12M_FREQM_CLK) {
		SYSCON->CLOCK_CTRL &= ~SYSCON_CLOCK_CTRL_FRO12MHZ_FREQM_ENA_MASK;
	}
	if ((uint32_t)sub_system == MCUX_XTAL32M_FREQM_CLK) {
		SYSCON->CLOCK_CTRL &= ~SYSCON_CLOCK_CTRL_XTAL32MHZ_FREQM_ENA_MASK;
	}
#endif

#if defined(CONFIG_COUNTER_NXP_MRT)
	if ((uint32_t)sub_system == MCUX_MRT_CLK) {
#if defined(CONFIG_SOC_FAMILY_LPC) || defined(CONFIG_SOC_SERIES_RW6XX) ||                          \
	defined(CONFIG_SOC_FAMILY_MCXN) || defined(CONFIG_SOC_SERIES_MCXW2XX)
		CLOCK_DisableClock(kCLOCK_Mrt);
#elif defined(CONFIG_SOC_FAMILY_NXP_IMXRT)
		CLOCK_DisableClock(kCLOCK_Mrt0);
#endif
	}
#if defined(CONFIG_SOC_SERIES_RW6XX)
	if ((uint32_t)sub_system == MCUX_FREEMRT_CLK) {
		CLOCK_DisableClock(kCLOCK_FreeMrt);
	}
#endif
#endif /* defined(CONFIG_COUNTER_NXP_MRT) */

#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXN) || \
	defined(CONFIG_SOC_FAMILY_MCXL) || defined(CONFIG_SOC_SERIES_IMXRT7XX)
	if ((uint32_t)sub_system == MCUX_FREQME_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
		CLOCK_DisableClock(kCLOCK_GateFREQME);
#elif defined(CONFIG_SOC_FAMILY_MCXN)
		CLOCK_DisableClock(kCLOCK_Freqme);
#else /* CONFIG_SOC_SERIES_IMXRT7XX */
		CLOCK_DisableClock(kCLOCK_Freqme0);
#endif
	}
#endif

#if defined(CONFIG_SOC_SERIES_IMXRT6XX) || \
	defined(CONFIG_SOC_SERIES_IMXRT5XX) || \
	defined(CONFIG_SOC_SERIES_RW6XX)
	if ((uint32_t)sub_system == MCUX_FREQME_CLK) {
		CLOCK_DisableClock(kCLOCK_Freqme);
	}
#endif

#if defined(CONFIG_SOC_SERIES_MCXAXX7)
	if ((uint32_t)sub_system == MCUX_VREF_CLK) {
		CLOCK_DisableClock(kCLOCK_GateVREF0);
	}
#elif defined(CONFIG_SOC_FAMILY_MCXN)
	if ((uint32_t)sub_system == MCUX_VREF_CLK) {
		CLOCK_DisableClock(kCLOCK_Vref);
	}
#endif
#if defined(CONFIG_EQDC_MCUX)
	if ((uint32_t)sub_system == MCUX_EQDC_CLK ||
	    (uint32_t)sub_system == MCUX_EQDC0_CLK) {
		CLOCK_DisableClock(kCLOCK_GateQDC0);
	}
#if (defined(FSL_FEATURE_SOC_EQDC_COUNT) && (FSL_FEATURE_SOC_EQDC_COUNT > 1))
	if ((uint32_t)sub_system == MCUX_EQDC1_CLK) {
		CLOCK_DisableClock(kCLOCK_GateQDC1);
	}
#endif /* FSL_FEATURE_SOC_EQDC_COUNT > 1 */
#endif

#if defined(CONFIG_PWM_MCUX_SCTIMER) && defined(SCT_CLOCKS)
	if ((uint32_t)sub_system == MCUX_SCTIMER_CLK) {
		CLOCK_DisableClock(mcux_syscon_sct_clocks[0]);
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp0), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP0_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_DisableClock(kCLOCK_GateOPAMP0);
#else
		CLOCK_DisableClock(kCLOCK_Opamp0);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp1), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP1_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_DisableClock(kCLOCK_GateOPAMP1);
#else
		CLOCK_DisableClock(kCLOCK_Opamp1);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp2), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP2_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_DisableClock(kCLOCK_GateOPAMP2);
#else
		CLOCK_DisableClock(kCLOCK_Opamp2);
#endif
	}
#endif

#if DT_NODE_HAS_STATUS(DT_NODELABEL(opamp3), okay)
	if ((uint32_t)sub_system == MCUX_OPAMP3_CLK) {
#if defined(CONFIG_SOC_FAMILY_MCXA)
		CLOCK_DisableClock(kCLOCK_GateOPAMP3);
#else
		CLOCK_DisableClock(kCLOCK_Opamp3);
#endif
	}
#endif

#if defined(CONFIG_COUNTER_MCUX_CTIMER) || defined(CONFIG_PWM_MCUX_CTIMER)
	{
		clock_ip_name_t gate;

		if (mcux_lpc_syscon_ctimer_gate((uint32_t)sub_system, &gate)) {
			CLOCK_DisableClock(gate);
		}
	}
#endif

	return 0;
}

static int mcux_lpc_syscon_clock_control_get_subsys_rate(const struct device *dev,
							 clock_control_subsys_t sub_system,
							 uint32_t *rate)
{
	uint32_t clock_name = (uint32_t)sub_system;

	switch (clock_name) {

#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXN) ||                          \
	defined(CONFIG_SOC_FAMILY_MCXL)
	case MCUX_FRO_HF_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_FroHf);
		break;
	case MCUX_FRO_12M_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_Fro12M);
		break;
#endif
#if defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
	case MCUX_FRO_HF_DIV_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_FroHfDiv);
		break;
#endif
#if defined(CONFIG_SOC_FAMILY_MCXN)
	case MCUX_CPU_AHB_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_BusClk);
		break;
	case MCUX_EXT_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_ExtClk);
		break;
#endif
#if defined(CONFIG_SOC_SERIES_IMXRT7XX)
	/* RT700 clock sources also used by FREQME: FRO1 (192 MHz) as the
	 * measured target and the system OSC (24 MHz crystal) as the reference
	 * timebase.
	 */
	case MCUX_FRO_HF_CLK:
		*rate = CLOCK_GetFroClkFreq(1U);
		break;
	case MCUX_EXT_CLK:
		*rate = CLOCK_GetSysOscFreq();
		break;
#endif
#if defined(CONFIG_SOC_SERIES_MCXW2XX)
	case MCUX_FRO_1M_CLK:
		*rate = CLOCK_GetFro1MFreq();
		break;
	case MCUX_FRO_HF_CLK:
		*rate = CLOCK_GetFroHfFreq();
		break;
	case MCUX_FRO_12M_CLK:
		*rate = CLOCK_GetFro12MFreq();
		break;
#endif

#if defined(CONFIG_I2C_MCUX_FLEXCOMM) || defined(CONFIG_SPI_MCUX_FLEXCOMM) ||                      \
	defined(CONFIG_UART_MCUX_FLEXCOMM) || defined(CONFIG_I2S_MCUX_FLEXCOMM)
	case MCUX_FLEXCOMM0_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(0);
		break;
	case MCUX_FLEXCOMM1_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(1);
		break;
	case MCUX_FLEXCOMM2_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(2);
		break;
	case MCUX_FLEXCOMM3_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(3);
		break;
	case MCUX_FLEXCOMM4_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(4);
		break;
	case MCUX_FLEXCOMM5_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(5);
		break;
	case MCUX_FLEXCOMM6_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(6);
		break;
	case MCUX_FLEXCOMM7_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(7);
		break;
	case MCUX_FLEXCOMM8_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(8);
		break;
	case MCUX_FLEXCOMM9_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(9);
		break;
	case MCUX_FLEXCOMM10_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(10);
		break;
	case MCUX_FLEXCOMM11_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(11);
		break;
	case MCUX_FLEXCOMM12_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(12);
		break;
	case MCUX_FLEXCOMM13_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(13);
		break;
	case MCUX_PMIC_I2C_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(15);
		break;
	case MCUX_HS_SPI_CLK:
#if defined(SYSCON_HSLSPICLKSEL_SEL_MASK)
		*rate = CLOCK_GetHsLspiClkFreq();
#else
		*rate = CLOCK_GetFlexCommClkFreq(14);
#endif
		break;
	case MCUX_HS_SPI1_CLK:
		*rate = CLOCK_GetFlexCommClkFreq(16);
		break;
#elif defined(CONFIG_NXP_LP_FLEXCOMM)
	case MCUX_FLEXCOMM0_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(0);
		break;
	case MCUX_FLEXCOMM1_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(1);
		break;
	case MCUX_FLEXCOMM2_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(2);
		break;
	case MCUX_FLEXCOMM3_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(3);
		break;
	case MCUX_FLEXCOMM4_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(4);
		break;
	case MCUX_FLEXCOMM5_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(5);
		break;
	case MCUX_FLEXCOMM6_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(6);
		break;
	case MCUX_FLEXCOMM7_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(7);
		break;
	case MCUX_FLEXCOMM8_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(8);
		break;
	case MCUX_FLEXCOMM9_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(9);
		break;

	case MCUX_FLEXCOMM10_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(10);
		break;

	case MCUX_FLEXCOMM11_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(11);
		break;

	case MCUX_FLEXCOMM12_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(12);
		break;

	case MCUX_FLEXCOMM13_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(13);
		break;

	case MCUX_FLEXCOMM17_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(17);
		break;

	case MCUX_FLEXCOMM18_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(18);
		break;

	case MCUX_FLEXCOMM19_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(19);
		break;

	case MCUX_FLEXCOMM20_CLK:
		*rate = CLOCK_GetLPFlexCommClkFreq(20);
		break;
#endif

		/* On RT7xx, flexcomm14 and 16 only can be LPSPI, flexcomm15 only can be I2C. */
#if defined(CONFIG_SOC_SERIES_IMXRT7XX) && defined(CONFIG_SOC_FAMILY_NXP_IMXRT)
	case MCUX_LPSPI14_CLK:
		*rate = CLOCK_GetLPSpiClkFreq(14);
		break;
	case MCUX_LPI2C15_CLK:
		*rate = CLOCK_GetLPI2cClkFreq(15);
		break;
	case MCUX_LPSPI16_CLK:
		*rate = CLOCK_GetLPSpiClkFreq(16);
		break;
#endif

#if (defined(FSL_FEATURE_SOC_USDHC_COUNT) && FSL_FEATURE_SOC_USDHC_COUNT)

#if defined(CONFIG_SOC_FAMILY_MCXN)
	case MCUX_USDHC1_CLK:
		*rate = CLOCK_GetUsdhcClkFreq();
		break;
#elif defined(CONFIG_SOC_SERIES_IMXRT7XX)
	case MCUX_USDHC1_CLK:
		*rate = CLOCK_GetUsdhcClkFreq(0);
		break;
	case MCUX_USDHC2_CLK:
		*rate = CLOCK_GetUsdhcClkFreq(1);
		break;
#else
	case MCUX_USDHC1_CLK:
		*rate = CLOCK_GetSdioClkFreq(0);
		break;
	case MCUX_USDHC2_CLK:
		*rate = CLOCK_GetSdioClkFreq(1);
		break;
#endif

#endif

#if (defined(FSL_FEATURE_SOC_SDIF_COUNT) && (FSL_FEATURE_SOC_SDIF_COUNT)) && CONFIG_MCUX_SDIF
	case MCUX_SDIF_CLK:
		*rate = CLOCK_GetSdioClkFreq();
		break;
#endif

#if defined(CONFIG_CAN_NXP_LPC_MCAN)
	case MCUX_MCAN_CLK:
#if (FSL_FEATURE_SOC_LPC_CAN_COUNT > 1)
		*rate = CLOCK_GetMCanClkFreq(0);
#else
		*rate = CLOCK_GetMCanClkFreq();
#endif
		break;
#if (FSL_FEATURE_SOC_LPC_CAN_COUNT > 1)
	case MCUX_MCAN1_CLK:
		*rate = CLOCK_GetMCanClkFreq(1);
		break;
#endif
#endif /* defined(CONFIG_CAN_NXP_LPC_MCAN) */

#if defined(CONFIG_COUNTER_MCUX_CTIMER) || defined(CONFIG_PWM_MCUX_CTIMER)
#if defined(CONFIG_SOC_SERIES_LPC54XXX)
	case MCUX_CTIMER0_CLK:
	case MCUX_CTIMER1_CLK:
	case MCUX_CTIMER2_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_CoreSysClk);
		break;
	case MCUX_CTIMER3_CLK:
	case MCUX_CTIMER4_CLK:
		*rate = CLOCK_GetAsyncApbClkFreq();
		break;
#else
	case MCUX_CTIMER0_CLK:
		*rate = CLOCK_GetCTimerClkFreq(0);
		break;
	case MCUX_CTIMER1_CLK:
		*rate = CLOCK_GetCTimerClkFreq(1);
		break;
	case MCUX_CTIMER2_CLK:
		*rate = CLOCK_GetCTimerClkFreq(2);
		break;
	case MCUX_CTIMER3_CLK:
		*rate = CLOCK_GetCTimerClkFreq(3);
		break;
	case MCUX_CTIMER4_CLK:
		*rate = CLOCK_GetCTimerClkFreq(4);
		break;
	case MCUX_CTIMER5_CLK:
		*rate = CLOCK_GetCTimerClkFreq(5);
		break;
	case MCUX_CTIMER6_CLK:
		*rate = CLOCK_GetCTimerClkFreq(6);
		break;
	case MCUX_CTIMER7_CLK:
		*rate = CLOCK_GetCTimerClkFreq(7);
		break;
#endif /* defined(CONFIG_SOC_SERIES_LPC54XXX) */
#endif
#if defined(CONFIG_COUNTER_NXP_MRT) || defined(CONFIG_SOC_SERIES_RW6XX) \
		|| defined(CONFIG_PWM_MCUX_SCTIMER)
	#if defined(CONFIG_COUNTER_NXP_MRT)
	case MCUX_MRT_CLK:
	#endif /* CONFIG_COUNTER_NXP_MRT */
	#if defined(CONFIG_SOC_SERIES_RW6XX)
	case MCUX_FREEMRT_CLK:
	#endif /* CONFIG_SOC_SERIES_RW6XX */
	#if defined(CONFIG_PWM_MCUX_SCTIMER)
	case MCUX_SCTIMER_CLK:
	#endif /* CONFIG_PWM_MCUX_SCTIMER */
	#ifdef CONFIG_SOC_SERIES_RW6XX
		/* RW6XX uses core clock for SCTimer/MRT, not bus clock */
		*rate = CLOCK_GetCoreSysClkFreq();
	#else
		*rate = CLOCK_GetFreq(kCLOCK_BusClk);
	#endif
		break;
#endif
#ifndef CONFIG_SOC_SERIES_RW6XX
	case MCUX_BUS_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_BusClk);
		break;
#endif

	case MCUX_SYSTEM_CLK:
		*rate = CLOCK_GetFreq(kCLOCK_CoreSysClk);
		break;

#if defined(CONFIG_I3C_MCUX)
	case MCUX_I3C_CLK:
#if CONFIG_SOC_FAMILY_MCXN
		*rate = CLOCK_GetI3cClkFreq(0);
#elif CONFIG_SOC_SERIES_MCXAXX7
		*rate = CLOCK_GetI3CFClkFreq(0);
#elif CONFIG_SOC_FAMILY_MCXA
		*rate = CLOCK_GetI3CFClkFreq();
#else
		*rate = CLOCK_GetI3cClkFreq();
#endif
		break;
#if (FSL_FEATURE_SOC_I3C_COUNT >= 2)
	case MCUX_I3C2_CLK:
#if CONFIG_SOC_FAMILY_MCXN
		*rate = CLOCK_GetI3cClkFreq(1);
#elif CONFIG_SOC_SERIES_MCXAXX7
		*rate = CLOCK_GetI3CFClkFreq(1);
#else
		*rate = CLOCK_GetI3cClkFreq();
#endif
		break;
#endif /* (FSL_FEATURE_SOC_I3C_COUNT >= 2) */
#if (FSL_FEATURE_SOC_I3C_COUNT >= 3)
	case MCUX_I3C3_CLK:
#if CONFIG_SOC_SERIES_MCXAXX7
		*rate = CLOCK_GetI3CFClkFreq(2);
#else
		*rate = CLOCK_GetI3cClkFreq(2);
#endif
		break;
#endif /* (FSL_FEATURE_SOC_I3C_COUNT >= 3) */
#if (FSL_FEATURE_SOC_I3C_COUNT >= 4)
	case MCUX_I3C4_CLK:
#if CONFIG_SOC_SERIES_MCXAXX7
		*rate = CLOCK_GetI3CFClkFreq(3);
#else
		*rate = CLOCK_GetI3cClkFreq(3);
#endif
		break;
#endif /* (FSL_FEATURE_SOC_I3C_COUNT >= 4) */

#endif /* CONFIG_I3C_MCUX */

#if defined(CONFIG_MIPI_DSI_MCUX_2L)
	case MCUX_MIPI_DSI_DPHY_CLK:
		*rate = CLOCK_GetMipiDphyClkFreq();
		break;
	case MCUX_MIPI_DSI_ESC_CLK:
		*rate = CLOCK_GetMipiDphyEscTxClkFreq();
		break;
	case MCUX_LCDIF_PIXEL_CLK:
#if defined(CONFIG_SOC_SERIES_IMXRT7XX) && defined(CONFIG_SOC_FAMILY_NXP_IMXRT)
		*rate = CLOCK_GetLcdifClkFreq();
#else
		*rate = CLOCK_GetDcPixelClkFreq();
#endif
		break;
#endif /* defined(CONFIG_MIPI_DSI_MCUX_2L)  */
#if defined(CONFIG_AUDIO_DMIC_MCUX)
	case MCUX_DMIC_CLK:
		*rate = CLOCK_GetDmicClkFreq();
		break;
#endif
#if defined(CONFIG_MEMC_MCUX_FLEXSPI)
	case MCUX_FLEXSPI_CLK:
#if (FSL_FEATURE_SOC_FLEXSPI_COUNT == 1)
		*rate = CLOCK_GetFlexspiClkFreq();
#else
		*rate = CLOCK_GetFlexspiClkFreq(0);
#endif
		break;
#if (FSL_FEATURE_SOC_FLEXSPI_COUNT == 2)
	case MCUX_FLEXSPI2_CLK:
		*rate = CLOCK_GetFlexspiClkFreq(1);
		break;
#endif
#endif /* CONFIG_MEMC_MCUX_FLEXSPI */

#if defined(CONFIG_I2S_MCUX_SAI)
#if defined(CONFIG_SOC_SERIES_IMXRT7XX)
	case MCUX_SAI0_CLK:
	case MCUX_SAI1_CLK:
	case MCUX_SAI2_CLK:
		*rate = CLOCK_GetSaiClkFreq();
		break;
#else
	case MCUX_SAI0_CLK:
#if (FSL_FEATURE_SOC_I2S_COUNT == 1)
		*rate = CLOCK_GetSaiClkFreq();
#else
		*rate = CLOCK_GetSaiClkFreq(0);
#endif
		break;
#if (FSL_FEATURE_SOC_I2S_COUNT == 2)
	case MCUX_SAI1_CLK:
		*rate = CLOCK_GetSaiClkFreq(1);
		break;
#endif
#endif /* CONFIG_SOC_SERIES_IMXRT7XX */
#endif /* CONFIG_I2S_MCUX_SAI */

#if defined(CONFIG_ETH_NXP_ENET_QOS) || defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
	case MCUX_ENET_QOS_CLK:
#ifdef CONFIG_SOC_FAMILY_MCXA
		*rate = CLOCK_GetCoreSysClkFreq();
#else
		*rate = CLOCK_GetFreq(kCLOCK_BusClk);
#endif /* CONFIG_SOC_FAMILY_MCXA */
		break;
#endif

#if defined(CONFIG_PTP_CLOCK_NXP_ENET_QOS) || defined(CONFIG_ETH_NXP_DWC_ETHER_QOS)
	case MCUX_ENET_QOS_PTP_CLK:
#if !defined(CONFIG_SOC_SERIES_LPC54XXX)
		*rate = CLOCK_GetEnetPtpRefClkFreq();
#elif DT_ENUM_HAS_VALUE(DT_NODELABEL(enet), phy_connection_type, rmii)
		/*
		 * The timestamp logic of the LPC546xx runs from the reference
		 * clock the PHY drives into the SoC, which RMII fixes at 50 MHz.
		 * No clock mux or gate is involved.
		 */
		*rate = MCUX_LPC546XX_ENET_RMII_REF_CLK_HZ;
#else
		return -ENOTSUP;
#endif
		break;
#endif

#ifdef CONFIG_ETH_NXP_ENET
	case MCUX_ENET_CLK:
#ifdef CONFIG_SOC_SERIES_RW6XX
		*rate = CLOCK_GetMainClkFreq();
#endif
		break;
#endif

#if defined(CONFIG_MIPI_DBI_NXP_LCDIC)
	case MCUX_LCDIC_CLK:
		*rate = CLOCK_GetLcdClkFreq();
		break;
#endif

#if defined(CONFIG_ADC_MCUX_LPADC)
	case MCUX_LPADC1_CLK:
#if (FSL_FEATURE_SOC_LPADC_COUNT == 1)
		*rate = CLOCK_GetAdcClkFreq();
#else
		*rate = CLOCK_GetAdcClkFreq(0);
#endif
		break;
#if (FSL_FEATURE_SOC_LPADC_COUNT >= 2)
	case MCUX_LPADC2_CLK:
		*rate = CLOCK_GetAdcClkFreq(1);
		break;
#endif
#if (FSL_FEATURE_SOC_LPADC_COUNT >= 3)
	case MCUX_LPADC3_CLK:
		*rate = CLOCK_GetAdcClkFreq(2);
		break;
#endif
#if (FSL_FEATURE_SOC_LPADC_COUNT >= 4)
	case MCUX_LPADC4_CLK:
		*rate = CLOCK_GetAdcClkFreq(3);
		break;
#endif

#endif /* CONFIG_ADC_MCUX_LPADC */

#if defined(CONFIG_CAN_MCUX_FLEXCAN)
	case MCUX_FLEXCAN0_CLK:
#if (defined(FSL_FEATURE_SOC_FLEXCAN_COUNT) && (FSL_FEATURE_SOC_FLEXCAN_COUNT == 1) && \
	!defined(CONFIG_SOC_MCXA346) && !defined(CONFIG_SOC_FAMILY_MCXN))
		*rate = CLOCK_GetFlexcanClkFreq();
#else
		*rate = CLOCK_GetFlexcanClkFreq(0);
#endif
		break;
#if defined(FSL_FEATURE_SOC_FLEXCAN_COUNT) && (FSL_FEATURE_SOC_FLEXCAN_COUNT > 1)
	case MCUX_FLEXCAN1_CLK:
		*rate = CLOCK_GetFlexcanClkFreq(1);
		break;
#endif /* defined(FSL_FEATURE_SOC_FLEXCAN_COUNT) */
#endif /* defined(CONFIG_CAN_MCUX_FLEXCAN) */

#if defined(CONFIG_MCUX_FLEXIO)
	case MCUX_FLEXIO0_CLK:
		*rate = CLOCK_GetFlexioClkFreq();
		break;
#endif /* defined(CONFIG_MCUX_FLEXIO) */

#if defined(CONFIG_I2S_MCUX_FLEXCOMM)
	case MCUX_AUDIO_MCLK:
		*rate = CLOCK_GetMclkClkFreq();
		break;
#endif /* defined(CONFIG_I2S_MCUX_FLEXCOMM) */

#if (defined(CONFIG_UART_MCUX_LPUART) && (defined(CONFIG_SOC_FAMILY_MCXA) || \
	defined(CONFIG_SOC_FAMILY_MCXL)))
	case MCUX_LPUART0_CLK:
		*rate = CLOCK_GetLpuartClkFreq(0);
		break;
	case MCUX_LPUART1_CLK:
		*rate = CLOCK_GetLpuartClkFreq(1);
		break;
	case MCUX_LPUART2_CLK:
		*rate = CLOCK_GetLpuartClkFreq(2);
		break;
	case MCUX_LPUART3_CLK:
		*rate = CLOCK_GetLpuartClkFreq(3);
		break;
	case MCUX_LPUART4_CLK:
		*rate = CLOCK_GetLpuartClkFreq(4);
		break;
#endif /* defined(CONFIG_UART_MCUX_LPUART) */

#if (defined(CONFIG_I2C_MCUX_LPI2C) && CONFIG_SOC_FAMILY_MCXA)
#if (defined(FSL_FEATURE_SOC_LPI2C_COUNT) && (FSL_FEATURE_SOC_LPI2C_COUNT == 1))
	case MCUX_LPI2C0_CLK:
		*rate = CLOCK_GetLpi2cClkFreq();
		break;
#else
	case MCUX_LPI2C0_CLK:
		*rate = CLOCK_GetLpi2cClkFreq(0);
		break;
	case MCUX_LPI2C1_CLK:
		*rate = CLOCK_GetLpi2cClkFreq(1);
		break;
	case MCUX_LPI2C2_CLK:
		*rate = CLOCK_GetLpi2cClkFreq(2);
		break;
	case MCUX_LPI2C3_CLK:
		*rate = CLOCK_GetLpi2cClkFreq(3);
		break;
#endif /* defined(FSL_FEATURE_SOC_LPI2C_COUNT) */
#endif /* defined(CONFIG_I2C_MCUX_LPI2C) */

#if (defined(CONFIG_I2C_MCUX_LPI2C) && defined(CONFIG_SOC_FAMILY_MCXL))
	case MCUX_LPI2C0_CLK:
		*rate = CLOCK_GetLpi2cClkFreq(0);
		break;
	case MCUX_LPI2C1_CLK:
		*rate = CLOCK_GetLpi2cClkFreq(1);
		break;
#endif /* defined(CONFIG_I2C_MCUX_LPI2C) && defined(CONFIG_SOC_FAMILY_MCXL) */

#if defined(CONFIG_DT_HAS_NXP_XSPI_ENABLED)
	case MCUX_XSPI0_CLK:
		*rate = CLOCK_GetXspiClkFreq(0);
		break;
	case MCUX_XSPI1_CLK:
		*rate = CLOCK_GetXspiClkFreq(1);
		break;
	case MCUX_XSPI2_CLK:
		*rate = CLOCK_GetXspiClkFreq(2);
		break;
#endif /* defined(CONFIG_DT_HAS_NXP_XSPI_ENABLED) */

#if (defined(CONFIG_SPI_NXP_LPSPI) && CONFIG_SOC_FAMILY_MCXA)
	case MCUX_LPSPI0_CLK:
		*rate = CLOCK_GetLpspiClkFreq(0);
		break;
	case MCUX_LPSPI1_CLK:
		*rate = CLOCK_GetLpspiClkFreq(1);
		break;
#endif /* defined(CONFIG_SPI_NXP_LPSPI) */

#if (defined(CONFIG_SPI_NXP_LPSPI) && defined(CONFIG_SOC_FAMILY_MCXL))
	case MCUX_LPSPI0_CLK:
		*rate = CLOCK_GetLpspiClkFreq(0);
		break;
	case MCUX_LPSPI1_CLK:
		*rate = CLOCK_GetLpspiClkFreq(1);
		break;
#endif /* defined(CONFIG_SPI_NXP_LPSPI) && defined(CONFIG_SOC_FAMILY_MCXL) */

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(micfil))
	case MCUX_MICFIL_CLK:
		*rate = CLOCK_GetMicfilClkFreq();
		break;
#endif

#if defined(CONFIG_WDT_MCUX_WWDT)
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt0)) || DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt))
	case MCUX_WWDT0_CLK:
#if defined(CONFIG_SOC_MIMXRT685S_CM33) || defined(CONFIG_SOC_MIMXRT595S_CM33) ||                  \
	defined(CONFIG_SOC_FAMILY_MCXN) || defined(CONFIG_SOC_MIMXRT798S_CM33_CPU0) ||             \
	defined(CONFIG_SOC_MIMXRT798S_CM33_CPU1)
		*rate = CLOCK_GetWdtClkFreq(0);
#elif defined(CONFIG_SOC_SERIES_MCXAXX7)
		*rate = CLOCK_GetWwdt0ClkFreq();
#elif defined(CONFIG_SOC_FAMILY_MCXA) || defined(CONFIG_SOC_FAMILY_MCXL)
		*rate = CLOCK_GetWwdtClkFreq();
#elif defined(CONFIG_SOC_SERIES_LPC54XXX)
		*rate = CLOCK_GetWdtOscFreq();
#else
		*rate = CLOCK_GetWdtClkFreq();
#endif
		break;
#endif
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt1))
	case MCUX_WWDT1_CLK:
#if defined(CONFIG_SOC_MIMXRT685S_CM33) || defined(CONFIG_SOC_MIMXRT595S_CM33) ||                  \
	defined(CONFIG_SOC_FAMILY_MCXN) || defined(CONFIG_SOC_MIMXRT798S_CM33_CPU0) ||             \
	defined(CONFIG_SOC_MIMXRT798S_CM33_CPU1)
		*rate = CLOCK_GetWdtClkFreq(1);
#elif defined(CONFIG_SOC_SERIES_MCXAXX7)
		*rate = CLOCK_GetWwdt1ClkFreq();
#else
		*rate = 0;
		return -EINVAL;
#endif
		break;
#endif
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(nxp_slcd)
	case MCUX_SLCD_CLK:
		*rate = 16384U; /* Fix 16.384kHz */
		break;
#endif

#if defined(CONFIG_EQDC_MCUX)
	case MCUX_EQDC_CLK:
	case MCUX_EQDC0_CLK:
	case MCUX_EQDC1_CLK:
		/* EQDC is clocked from the AHB/bus clock on MCXA */
		*rate = CLOCK_GetFreq(kCLOCK_BusClk);
		break;
#endif
	default:
		/* Report an unknown identifier instead of leaving *rate untouched. */
		return -ENOTSUP;
	}

	return 0;
}

#if defined(CONFIG_MEMC)
/*
 * Weak implementation of flexspi_clock_set_freq- SOC implementations are
 * expected to override this
 */
__weak int flexspi_clock_set_freq(uint32_t clock_name, uint32_t freq)
{
	ARG_UNUSED(clock_name);
	ARG_UNUSED(freq);
	return -ENOTSUP;
}
#endif

/*
 * Since this function is used to reclock the FlexSPI when running in
 * XIP, it must be located in RAM when MEMC driver is enabled.
 */
#ifdef CONFIG_MEMC
#define SYSCON_SET_FUNC_ATTR __ramfunc
#else
#define SYSCON_SET_FUNC_ATTR
#endif

#if defined(CONFIG_SOC_FAMILY_MCXN)
#define MCXN_SAI_44K1_FAMILY_CLOCK_RATE_HZ 11289600U
#define MCXN_SAI_48K_FAMILY_CLOCK_RATE_HZ  12288000U

#define MCXN_SAI_AUDIO_PLL_44K1_FAMILY_FREQ_HZ 22579200U
#define MCXN_SAI_AUDIO_PLL_48K_FAMILY_FREQ_HZ  24576000U

#define MCXN_SAI_AUDIO_PLL_44K1_FAMILY_PLL_SS_MDIV 2651712809U
#define MCXN_SAI_AUDIO_PLL_48K_FAMILY_PLL_SS_MDIV  2886218023U

static int mcux_lpc_syscon_set_mcxn_sai_rate(uint32_t clock_name, uint32_t clock_rate)
{
	clock_attach_id_t attach_id;
	clock_div_name_t sai_div_name;
	pll_error_t pll_err;
	uint32_t sai_id;

	pll_setup_t pll_setup = {.pllctrl = SCG_SPLLCTRL_SOURCE(1U) | SCG_SPLLCTRL_LIMUPOFF(1U) |
					    SCG_SPLLCTRL_SELR(4U) | SCG_SPLLCTRL_SELI(4U) |
					    SCG_SPLLCTRL_SELP(3U),
				 .pllndiv = SCG_SPLLNDIV_NDIV(12U),
				 .pllpdiv = SCG_SPLLPDIV_PDIV(7U),
				 .pllsscg[1] = SCG_SPLLSSCG1_SEL_SS_MDIV(1U)};

	switch (clock_name) {
	case MCUX_SAI0_CLK:
		attach_id = kPLL1_CLK0_to_SAI0;
		sai_div_name = kCLOCK_DivSai0Clk;
		sai_id = 0U;
		break;
	case MCUX_SAI1_CLK:
		attach_id = kPLL1_CLK0_to_SAI1;
		sai_div_name = kCLOCK_DivSai1Clk;
		sai_id = 1U;
		break;
	default:
		return -ENOTSUP;
	}

	switch (clock_rate) {
	case MCXN_SAI_44K1_FAMILY_CLOCK_RATE_HZ:
		pll_setup.pllsscg[0] = MCXN_SAI_AUDIO_PLL_44K1_FAMILY_PLL_SS_MDIV;
		pll_setup.pllRate = MCXN_SAI_AUDIO_PLL_44K1_FAMILY_FREQ_HZ;
		break;
	case MCXN_SAI_48K_FAMILY_CLOCK_RATE_HZ:
		pll_setup.pllsscg[0] = MCXN_SAI_AUDIO_PLL_48K_FAMILY_PLL_SS_MDIV;
		pll_setup.pllRate = MCXN_SAI_AUDIO_PLL_48K_FAMILY_FREQ_HZ;
		break;
	default:
		return -ENOTSUP;
	}

	pll_err = CLOCK_SetPLL1Freq(&pll_setup);
	if (pll_err != kStatus_PLL_Success) {
		return -EIO;
	}

	CLOCK_SetClkDiv(kCLOCK_DivPLL1Clk0, 2U);
	CLOCK_SetClkDiv(sai_div_name, 1U);
	CLOCK_AttachClk(attach_id);
	CLOCK_SetupSaiMclk(sai_id, clock_rate);

	return 0;
}
#endif

static int SYSCON_SET_FUNC_ATTR mcux_lpc_syscon_clock_control_set_subsys_rate(
	const struct device *dev, clock_control_subsys_t subsys, clock_control_subsys_rate_t rate)
{
	uint32_t clock_name = (uintptr_t)subsys;
	uint32_t clock_rate = (uintptr_t)rate;

	switch (clock_name) {
#if defined(CONFIG_SOC_FAMILY_MCXN)
	case MCUX_SAI0_CLK:
	case MCUX_SAI1_CLK:
		return mcux_lpc_syscon_set_mcxn_sai_rate(clock_name, clock_rate);
#endif
#if defined(CONFIG_SOC_SERIES_IMXRT7XX)
	case MCUX_USB0_CLK:
		return CLOCK_EnableUsbhs0Clock(kCLOCK_Usb480M, clock_rate) ? 0 : -EINVAL;
	case MCUX_USB1_CLK:
		return 0;
	case MCUX_USBPHY_REF_CLK:
		return CLOCK_EnableUsbhs0PhyPllClock(kCLOCK_Usbphy480M, clock_rate) ? 0 : -EINVAL;
#endif
	case MCUX_FLEXSPI_CLK:
#if defined(CONFIG_MEMC)
		/* The SOC is using the FlexSPI for XIP. Therefore,
		 * the FlexSPI itself must be managed within the function,
		 * which is SOC specific.
		 */
		return flexspi_clock_set_freq(clock_name, clock_rate);
#endif
#if defined(CONFIG_MIPI_DBI_NXP_LCDIC)
	case MCUX_LCDIC_CLK:
		/* Set LCDIC clock div */
		uint32_t root_rate = (CLOCK_GetLcdClkFreq() *
				      ((CLKCTL0->LCDFCLKDIV & CLKCTL0_LCDFCLKDIV_DIV_MASK) + 1));
		CLOCK_SetClkDiv(kCLOCK_DivLcdClk, (root_rate / clock_rate));
		return 0;
#endif
	default:
		/* Silence unused variable warning */
		ARG_UNUSED(clock_rate);
		return -ENOTSUP;
	}
}

static int mcux_lpc_syscon_clock_control_configure(const struct device *dev,
						   clock_control_subsys_t sub_system, void *data)
{
#ifdef CONFIG_SOC_SERIES_RW6XX
#define FLEXCOMM_LP_CLK_DECODE(n) (n & 0x80)
	uint32_t clock_name = (uint32_t)sub_system;
	int flexcomm_num = -1;

	switch (clock_name) {
	case MCUX_FLEXCOMM0_CLK:
	case MCUX_FLEXCOMM0_LP_CLK:
		flexcomm_num = 0;
		break;
	case MCUX_FLEXCOMM1_CLK:
	case MCUX_FLEXCOMM1_LP_CLK:
		flexcomm_num = 1;
		break;
	case MCUX_FLEXCOMM2_CLK:
	case MCUX_FLEXCOMM2_LP_CLK:
		flexcomm_num = 2;
		break;
	case MCUX_FLEXCOMM3_CLK:
	case MCUX_FLEXCOMM3_LP_CLK:
		flexcomm_num = 3;
		break;
	case MCUX_WWDT0_CLK:
		return 0;
	default:
		return -ENOTSUP;
	}

	if (flexcomm_num >= 0) {
		static uint32_t frgclksels[4];
		static uint32_t frgctls[4];

		if (FLEXCOMM_LP_CLK_DECODE(clock_name)) {
			frgclksels[flexcomm_num] = CLKCTL1->FLEXCOMM[flexcomm_num].FRGCLKSEL;
			frgctls[flexcomm_num] = CLKCTL1->FLEXCOMM[flexcomm_num].FRGCTL;
			CLKCTL1->FLEXCOMM[flexcomm_num].FRGCLKSEL = 0;
			CLKCTL1->FLEXCOMM[flexcomm_num].FRGCTL = 0;
		} else {
			CLKCTL1->FLEXCOMM[flexcomm_num].FRGCLKSEL = frgclksels[flexcomm_num];
			CLKCTL1->FLEXCOMM[flexcomm_num].FRGCTL = frgctls[flexcomm_num];
		}
	}
#endif
	return 0;
}

static DEVICE_API(clock_control, mcux_lpc_syscon_api) = {
	.on = mcux_lpc_syscon_clock_control_on,
	.off = mcux_lpc_syscon_clock_control_off,
	.get_rate = mcux_lpc_syscon_clock_control_get_subsys_rate,
	.set_rate = mcux_lpc_syscon_clock_control_set_subsys_rate,
	.configure = mcux_lpc_syscon_clock_control_configure,
};

#define LPC_CLOCK_INIT(n)                                                                          \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, PRE_KERNEL_1,                             \
			      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &mcux_lpc_syscon_api);

DT_INST_FOREACH_STATUS_OKAY(LPC_CLOCK_INIT)
