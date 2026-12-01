/*
 * Copyright (c) 2025-2026 Microchip Technology Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "device_subsys.h"
#if defined(CONFIG_SOC_FAMILY_MICROCHIP_SAM_D5X_E5X) ||                                            \
	defined(CONFIG_SOC_FAMILY_MICROCHIP_PIC32CX_SG)
#include <zephyr/drivers/clock_control/mchp_clock_sam_d5x_e5x.h>
#include <zephyr/dt-bindings/clock/mchp_sam_d5x_e5x_clock.h>
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_SAM_D5X_E5X */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_JH
#include <zephyr/drivers/clock_control/mchp_clock_pic32cm_jh.h>
#include <zephyr/dt-bindings/clock/mchp_pic32cm_jh_clock.h>
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_JH */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CZ_CA
#include <zephyr/drivers/clock_control/mchp_clock_pic32cz_ca.h>
#include <zephyr/dt-bindings/clock/mchp_pic32cz_ca_clock.h>
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CZ_CA */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_PL
#include <zephyr/drivers/clock_control/mchp_clock_pic32cm_pl.h>
#include <zephyr/dt-bindings/clock/mchp_pic32cm_pl_clock.h>
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_PL */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CK_SG_GC
#include <zephyr/drivers/clock_control/mchp_clock_pic32ck_sg_gc.h>
#include <zephyr/dt-bindings/clock/mchp_pic32ck_sg_gc_clock.h>
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CK_SG_GC */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_SG_GC
#include <zephyr/drivers/clock_control/mchp_clock_pic32cm_sg_gc.h>
#include <zephyr/dt-bindings/clock/mchp_pic32cm_sg_gc_clock.h>
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_SG_GC */

#define XOSC_STARTUP_US 500

static const struct device_subsys_data subsys_data[] = {
#if defined(CONFIG_SOC_FAMILY_MICROCHIP_SAM_D5X_E5X) ||                                            \
	defined(CONFIG_SOC_FAMILY_MICROCHIP_PIC32CX_SG)
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_APBB_SERCOM3},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM3_CORE},
	{
		.subsys = (void *)CLOCK_MCHP_XOSC_ID_XOSC1,
		.startup_us = XOSC_STARTUP_US,
	},
	{.subsys = (void *)CLOCK_MCHP_XOSC32K_ID_XOSC32K}
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_SAM_D5X_E5X */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_JH
#if defined(CONFIG_BOARD_PIC32CM_JH01_CNANO)
	/* cnano: SERCOM1 is the console UART and XOSC/XOSC32K crystals do not
	 * start up, so test the internal OSC32K and a spare GCLK generator instead.
	 */
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_APBC_SERCOM3},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM3_CORE},
	{.subsys = (void *)CLOCK_MCHP_GCLKGEN_ID_GEN3},
	{.subsys = (void *)CLOCK_MCHP_OSC32K_ID_OSC32K}
#else
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_APBC_SERCOM1},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM3_CORE},
	{
		.subsys = (void *)CLOCK_MCHP_XOSC_ID,
		.startup_us = XOSC_STARTUP_US,
	},
	{.subsys = (void *)CLOCK_MCHP_XOSC32K_ID_XOSC1K}
#endif /* CONFIG_BOARD_PIC32CM_JH01_CNANO */

#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_JH */
#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CZ_CA
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_SERCOM3},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM4_CORE},
	{
		.subsys = (void *)CLOCK_MCHP_XOSC_ID,
		.startup_us = XOSC_STARTUP_US,
	},
	{.subsys = (void *)CLOCK_MCHP_XOSC32K_ID}
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CZ_CA */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_PL
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_APBC_TC0},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM0_CORE},
	{.subsys = (void *)CLOCK_MCHP_GCLKGEN_ID_GEN3},
	{.subsys = (void *)CLOCK_MCHP_XOSC32K_ID_XOSC32K}
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_PL */

#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CK_SG_GC
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_SERCOM3_APB},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM4_CORE},
#if defined CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_SG_GC
	{.subsys = (void *)CLOCK_MCHP_MCLKPERIPH_ID_SERCOM3},
	{.subsys = (void *)CLOCK_MCHP_GCLKPERIPH_ID_SERCOM3_CORE},
	{
		.subsys = (void *)CLOCK_MCHP_XOSC_ID,
		.startup_us = XOSC_STARTUP_US,
	},
	{.subsys = (void *)CLOCK_MCHP_XOSC32K_ID}
#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CK_SG_GC */

#endif /* CONFIG_SOC_FAMILY_MICROCHIP_PIC32CM_SG_GC */
};

static const struct device_data devices[] = {{.dev = DEVICE_DT_GET(DT_NODELABEL(clock)),
					      .subsys_data = subsys_data,
					      .subsys_cnt = ARRAY_SIZE(subsys_data)}};
