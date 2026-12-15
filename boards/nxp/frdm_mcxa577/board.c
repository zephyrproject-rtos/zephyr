/*
 * Copyright 2025-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/dt-bindings/clock/mcux_lpc_syscon_clock.h>
#include <flash_clock_setup.h>
#include <fsl_clock.h>
#include <fsl_spc.h>
#include <soc.h>
#if defined(CONFIG_UDC_NXP_EHCI) || defined(CONFIG_UHC_NXP_EHCI)
#define SCG_TRIM_UNLOCK_KEY 0x5a5a0001U
#define BOARD_XTAL_FREQ_HZ  24000000U
#endif

/* Core clock frequency: 200MHz from PLL */
#define CLOCK_INIT_CORE_CLOCK 200000000U
/* System clock frequency. */
extern uint32_t SystemCoreClock;

void board_early_init_hook(void)
{
	spc_active_mode_core_ldo_option_t ldoOption;
	spc_sram_voltage_config_t sramOption;

	/* Get the CPU Core frequency */
	CLOCK_SetupFRO12MClocking();
	CLOCK_AttachClk(kFRO12M_to_MAIN_CLK);
	CLOCK_SetClockDiv(kCLOCK_DivFRO_HF, 1);
	CLOCK_SetClockDiv(kCLOCK_DivFRO_LF, 1);

	/* Set the LDO_CORE VDD regulator level */
	ldoOption.CoreLDOVoltage = kSPC_CoreLDO_OverDriveVoltage;
	ldoOption.CoreLDODriveStrength = kSPC_CoreLDO_NormalDriveStrength;
	(void)SPC_SetActiveModeCoreLDORegulatorConfig(SPC0, &ldoOption);
	/* Configure Flash to support different voltage level and frequency */
	CLOCK_SetFLASHAccessCyclesForFreq(CLOCK_INIT_CORE_CLOCK, kOD_Mode);
	/* Specifies the operating voltage for the SRAM's read/write timing margin */
	sramOption.operateVoltage = kSPC_sramOperateAt1P2V;
	sramOption.requestVoltageUpdate = true;
	(void)SPC_SetSRAMOperateVoltage(SPC0, &sramOption);

	/*!< Set up system dividers */
	CLOCK_SetClockDiv(kCLOCK_DivFRO_HF, 4U); /* !< Set SYSCON.FROHFDIV divider to value 4 */
	CLOCK_SetupFROHFClocking(192000000U);    /*!< Enable FRO HF(192MHz) output */
	CLOCK_SetupFRO12MClocking();             /*!< Setup FRO12M clock */
	CLOCK_SetupExtClocking(24000000U);       /*!< Enable OSC with 24000000 HZ */
	CLOCK_SetSysOscMonitorMode(
		kSCG_SysOscMonitorDisable); /* System OSC Clock Monitor is disabled */

	if (IS_ENABLED(CONFIG_FLASH_MCUX_FLEXSPI_XIP)) {
		/* Reconfiguring PLL1 would stop the ROM's FlexSPI clock. */
		flexspi_select_clock(kFRO_HF_to_FLEXSPI);
	}

	/*!< Set up PLL1 */
	const pll_setup_t pll1Setup = {.pllctrl = SCG_SPLLCTRL_SOURCE(0U) | SCG_SPLLCTRL_SELI(53U) |
						  SCG_SPLLCTRL_SELP(26U) |
						  SCG_SPLLCTRL_BYPASSPOSTDIV2_MASK,
				       .pllndiv = SCG_SPLLNDIV_NDIV(6U),
				       .pllpdiv = SCG_SPLLPDIV_PDIV(2U),
				       .pllmdiv = SCG_SPLLMDIV_MDIV(100U),
				       .pllRate = 200000000U};
	CLOCK_SetPLL1Freq(&pll1Setup); /*!< Configure PLL1 to the desired values */
	CLOCK_SetPll1MonitorMode(kSCG_Pll1MonitorDisable); /* Pll1 Monitor is disabled */

	CLOCK_AttachClk(kPll1Clk_to_MAIN_CLK); /* !< Switch MAIN_CLK to kPll1Clk */

	/*!< Set up dividers */
	CLOCK_SetClockDiv(kCLOCK_DivFRO_LF, 1U);  /* !< Set SYSCON.FROLFDIV divider to value 1 */
	CLOCK_SetClockDiv(kCLOCK_DivPLL1CLK, 4U); /* !< Set SYSCON.PLL1CLKDIV divider to value 4 */

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(porta))
	RESET_ReleasePeripheralReset(kPORT0_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GatePORT0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(portb))
	RESET_ReleasePeripheralReset(kPORT1_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GatePORT1);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(portc))
	RESET_ReleasePeripheralReset(kPORT2_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GatePORT2);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(portd))
	RESET_ReleasePeripheralReset(kPORT3_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GatePORT3);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(porte))
	RESET_ReleasePeripheralReset(kPORT4_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GatePORT4);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(portf))
	CLOCK_EnableClock(kCLOCK_GatePORT5);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio0))
	RESET_ReleasePeripheralReset(kGPIO0_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateGPIO0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio1))
	RESET_ReleasePeripheralReset(kGPIO1_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateGPIO1);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio2))
	RESET_ReleasePeripheralReset(kGPIO2_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateGPIO2);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio3))
	RESET_ReleasePeripheralReset(kGPIO3_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateGPIO3);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio4))
	RESET_ReleasePeripheralReset(kGPIO4_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateGPIO4);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio5))
	CLOCK_EnableClock(kCLOCK_GateGPIO5);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpuart0))
	CLOCK_SetClockDiv(kCLOCK_DivLPUART0, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPUART0);
	RESET_ReleasePeripheralReset(kLPUART0_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpuart1))
	CLOCK_SetClockDiv(kCLOCK_DivLPUART1, 1u);
	CLOCK_AttachClk(kPll1ClkDiv_to_LPUART1);
	RESET_ReleasePeripheralReset(kLPUART1_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpuart2))
	CLOCK_SetClockDiv(kCLOCK_DivLPUART2, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPUART2);
	RESET_ReleasePeripheralReset(kLPUART2_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpuart3))
	CLOCK_SetClockDiv(kCLOCK_DivLPUART3, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPUART3);
	RESET_ReleasePeripheralReset(kLPUART3_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpuart4))
	CLOCK_SetClockDiv(kCLOCK_DivLPUART4, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPUART4);
	RESET_ReleasePeripheralReset(kLPUART4_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpuart5))
	CLOCK_SetClockDiv(kCLOCK_DivLPUART5, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPUART5);
	RESET_ReleasePeripheralReset(kLPUART5_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpi2c0))
	CLOCK_SetClockDiv(kCLOCK_DivLPI2C0, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPI2C0);
	RESET_ReleasePeripheralReset(kLPI2C0_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpi2c1))
	CLOCK_SetClockDiv(kCLOCK_DivLPI2C1, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPI2C1);
	RESET_ReleasePeripheralReset(kLPI2C1_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpi2c2))
	CLOCK_SetClockDiv(kCLOCK_DivLPI2C2, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPI2C2);
	RESET_ReleasePeripheralReset(kLPI2C2_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpi2c3))
	CLOCK_SetClockDiv(kCLOCK_DivLPI2C3, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPI2C3);
	RESET_ReleasePeripheralReset(kLPI2C3_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpi2c4))
	CLOCK_SetClockDiv(kCLOCK_DivLPI2C4, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPI2C4);
	RESET_ReleasePeripheralReset(kLPI2C4_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpspi0))
	CLOCK_SetClockDiv(kCLOCK_DivLPSPI0, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPSPI0);
	RESET_ReleasePeripheralReset(kLPSPI0_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpspi1))
	CLOCK_SetClockDiv(kCLOCK_DivLPSPI1, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPSPI1);
	RESET_ReleasePeripheralReset(kLPSPI1_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpspi2))
	CLOCK_SetClockDiv(kCLOCK_DivLPSPI2, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPSPI2);
	RESET_ReleasePeripheralReset(kLPSPI2_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpspi3))
	CLOCK_SetClockDiv(kCLOCK_DivLPSPI3, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPSPI3);
	RESET_ReleasePeripheralReset(kLPSPI3_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpspi4))
	CLOCK_SetClockDiv(kCLOCK_DivLPSPI4, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPSPI4);
	RESET_ReleasePeripheralReset(kLPSPI4_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpspi5))
	CLOCK_SetClockDiv(kCLOCK_DivLPSPI5, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPSPI5);
	RESET_ReleasePeripheralReset(kLPSPI5_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpadc0)) || DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpadc1))
	CLOCK_SetClockDiv(kCLOCK_DivADC, 1u);
	CLOCK_AttachClk(kFRO_LF_DIV_to_ADC);

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpadc0))
	CLOCK_EnableClock(kCLOCK_GateADC0);
	RESET_ReleasePeripheralReset(kADC0_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpadc1))
	CLOCK_EnableClock(kCLOCK_GateADC1);
	RESET_ReleasePeripheralReset(kADC1_RST_SHIFT_RSTn);
#endif
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(i3c0))
	CLOCK_AttachClk(kFRO_LF_DIV_to_I3C0FCLK);
	CLOCK_SetClockDiv(kCLOCK_DivI3C0_FCLK, 1U);
	RESET_ReleasePeripheralReset(kI3C0_RST_SHIFT_RSTn);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lpcmp0))
	CLOCK_AttachClk(kFRO_LF_DIV_to_CMP0);
	CLOCK_SetClockDiv(kCLOCK_DivCMP0_FUNC, 1U);
	CLOCK_EnableClock(kCLOCK_GateCMP0);
	SPC_EnableActiveModeAnalogModules(SPC0, (kSPC_controlCmp0 | kSPC_controlCmp0Dac));
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer0))
	CLOCK_SetClockDiv(kCLOCK_DivCTIMER0, 1u);
	CLOCK_AttachClk(kPll1ClkDiv_to_CTIMER0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer1))
	CLOCK_SetClockDiv(kCLOCK_DivCTIMER1, 1u);
	CLOCK_AttachClk(kPll1ClkDiv_to_CTIMER1);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer2))
	CLOCK_SetClockDiv(kCLOCK_DivCTIMER2, 1u);
	CLOCK_AttachClk(kPll1ClkDiv_to_CTIMER2);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer3))
	CLOCK_SetClockDiv(kCLOCK_DivCTIMER3, 1u);
	CLOCK_AttachClk(kPll1ClkDiv_to_CTIMER3);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ctimer4))
	CLOCK_SetClockDiv(kCLOCK_DivCTIMER4, 1u);
	CLOCK_AttachClk(kPll1ClkDiv_to_CTIMER4);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ostimer0))
	CLOCK_AttachClk(kCLK_1M_to_OSTIMER);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(lptmr0))

/*
 * Clock Select Decides what input source the lptmr will clock from
 *
 * 0 <- Reserved
 * 1 <- 16K FRO
 * 2 <- Reserved
 * 3 <- Combination of clocks configured in MRCC_LPTMR0_CLKSEL[MUX] field
 */
#if DT_PROP(DT_NODELABEL(lptmr0), clk_source) == 0x1
	CLOCK_SetupFRO16KClocking(kCLKE_16K_SYSTEM | kCLKE_16K_COREMAIN | kCLKE_16K_VBAT);
#elif DT_PROP(DT_NODELABEL(lptmr0), clk_source) == 0x3
	CLOCK_AttachClk(kFRO_LF_DIV_to_LPTMR0);
	CLOCK_SetClockDiv(kCLOCK_DivLPTMR0, 1u);
#endif /* DT_PROP(DT_NODELABEL(lptmr0), clk_source) */

#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(espi0))
	CLOCK_SetClockDiv(kCLOCK_DivESPI0, 1u);
	CLOCK_AttachClk(kFRO_HF_to_ESPI);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(edma0))
	RESET_ReleasePeripheralReset(kDMA0_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateDMA0);
	/* Release DMA0 request */
	for (uint8_t i = 0; i < AHBSC_SEC_GP_REG_COUNT / 2; i++) {
		AHBSC->SEC_GP_REG[i] = 0xFFFFFFFF;
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(edma1))
	RESET_ReleasePeripheralReset(kDMA1_RST_SHIFT_RSTn);
	CLOCK_EnableClock(kCLOCK_GateDMA1);
	/* Release DMA1 request */
	for (uint8_t i = AHBSC_SEC_GP_REG_COUNT / 2; i < AHBSC_SEC_GP_REG_COUNT; i++) {
		AHBSC->SEC_GP_REG[i] = 0xFFFFFFFF;
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt0))
	CLOCK_SetClockDiv(kCLOCK_DivWWDT0, 1u);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(wwdt1))
	CLOCK_SetClockDiv(kCLOCK_DivWWDT1, 1u);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(enet))
	CLOCK_AttachClk(kNONE_to_ENETRMII);
	CLOCK_EnableClock(kCLOCK_GateENET0);
#if defined(CONFIG_PTP_CLOCK_DWC_MAC)
	/* Attach PLL1 (200 MHz) to the ENET QoS PTP reference clock. */
	CLOCK_AttachClk(kPll1Clk_to_ENETPTPREF);
	CLOCK_SetClockDiv(kCLOCK_DivE1588, 1u);
	CLOCK_EnableClock(kCLOCK_GateE1588);
#endif
	RESET_PeripheralReset(kENET0_RST_SHIFT_RSTn);
#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(t1s))
	/* TENBASET_PHY needs 100 MHz clock */
	CLOCK_AttachClk(kPll1Clk_to_TENBASET_PHY);
	CLOCK_SetClockDiv(kCLOCK_DivTENBASET_PHY0, 2);
	CLOCK_EnableClock(kCLOCK_GateTENBASET_PHY0);
	RESET_PeripheralReset(kT1S0_RST_SHIFT_RSTn);
	/* Connect ENET to internal TENBASET_PHY0 */
	SYSCON->ENET_CTRL = SYSCON_ENET_CTRL_PHY_SEL(1) | SYSCON_ENET_CTRL_PHY_INTF(0);
#else
	/*
	 * Connect ENET to external PHY over MII (Rev B pilot board).
	 * PHY_INTF: 0 = MII, 1 = RMII. MII avoids ERR053383, under which
	 * ENET can intermittently fail to receive in RMII mode.
	 */
	SYSCON->ENET_CTRL = SYSCON_ENET_CTRL_PHY_SEL(0) | SYSCON_ENET_CTRL_PHY_INTF(0);
#endif
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexcan0))
	/* FRO_HF (192 MHz) / 3 = 64 MHz: allows exact 75% SP at 8 Mbps (8 TQ) */
	CLOCK_SetClockDiv(kCLOCK_DivFLEXCAN0, 3U);
	CLOCK_AttachClk(kFRO_HF_to_FLEXCAN0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexspi))
	if (IS_ENABLED(CONFIG_FLASH_MCUX_FLEXSPI_XIP)) {
		/* PLL1 is stable; restore it without resetting FlexSPI or changing the divider. */
		flexspi_select_clock(kPll1Clk_to_FLEXSPI);
	} else {
		/* FRO_HF (192 MHz) / 4 = 48 MHz FlexSPI root clock */
		CLOCK_SetClockDiv(kCLOCK_DivFLEXSPI0, 4U);
		CLOCK_AttachClk(kFRO_HF_to_FLEXSPI);
		CLOCK_EnableClock(kCLOCK_GateFLEXSPI0);
		RESET_ReleasePeripheralReset(kFLEXSPI0_RST_SHIFT_RSTn);
	}
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(flexio0))
	CLOCK_SetClockDiv(kCLOCK_DivFLEXIO0, 1u);
	CLOCK_AttachClk(kFRO_HF_to_FLEXIO0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(ewm0))
	RESET_ReleasePeripheralReset(kEWM0_RST_SHIFT_RSTn);
	CLOCK_SetupFRO16KClocking(kCLKE_16K_SYSTEM | kCLKE_16K_COREMAIN | kCLKE_16K_VBAT);
	CLOCK_EnableClock(kCLOCK_GateEWM0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(dac0))
	SPC_EnableActiveModeAnalogModules(SPC0, kSPC_controlDac0);
	CLOCK_AttachClk(kFRO_LF_DIV_to_DAC0);
	CLOCK_SetClockDiv(kCLOCK_DivDAC0, 1u);
	CLOCK_EnableClock(kCLOCK_GateDAC0);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(rtc))
	/* RTC uses the OSC32K (32.768 kHz) as its clock source */
	CLOCK_SetupOsc32KClocking(kCLOCK_Osc32kToAll);
#endif

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(tsi0))
	CLOCK_SetupFRO16KClocking(kCLKE_16K_SYSTEM | kCLKE_16K_COREMAIN | kCLKE_16K_VBAT);
	CLOCK_SetupOsc32KClocking(kCLOCK_Osc32kToAll);
	CLOCK_AttachClk(kFRO_HF_DIV_to_TSI0);
	CLOCK_SetClockDiv(kCLOCK_DivTSI0, 4);
	CLOCK_EnableClock(kCLOCK_GateTSI0);
#endif

#if ((DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usb0)) && defined(CONFIG_UDC_NXP_EHCI)) ||              \
	(DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usbh0)) && defined(CONFIG_UHC_NXP_EHCI)))
	/* Voltage delay for USB LDO ramp-up */
	SPC0->ACTIVE_VDELAY = 0x0500;
	SPC0->ACTIVE_CFG |= SPC_ACTIVE_CFG_CORELDO_VDD_DS_MASK;
	SPC0->ACTIVE_CFG |= SPC_ACTIVE_CFG_CORELDO_VDD_LVL(0x3);
	while (SPC0->SC & SPC_SC_BUSY_MASK) {
	};
	/* Unlock SCG trim registers and enable LDO for USB PHY */
	if (0u == (SCG0->LDOCSR & SCG_LDOCSR_LDOEN_MASK)) {
		SCG0->TRIM_LOCK = SCG_TRIM_UNLOCK_KEY;
		SCG0->LDOCSR |= SCG_LDOCSR_LDOEN_MASK;
		while (0U == (SCG0->LDOCSR & SCG_LDOCSR_VOUT_OK_MASK)) {
		};
	}
	CLOCK_AttachClk(kPHY_CLK_XTAL_to_USBHS);
	CLOCK_AttachClk(kCLK_IN_to_USBHS_PHY);
	CLOCK_EnableClock(kCLOCK_GateUSBHS);
	CLOCK_EnableClock(kCLOCK_GateUSBHS_PHY);
	CLOCK_SetClockDiv(kCLOCK_DivUSBHS_PHY, 1);
	CLOCK_EnableUsbhsPhyPllClock(BOARD_XTAL_FREQ_HZ);
	CLOCK_EnableUsbhsClock();
#endif

	/* Set SystemCoreClock variable. */
	SystemCoreClock = CLOCK_INIT_CORE_CLOCK;
}
