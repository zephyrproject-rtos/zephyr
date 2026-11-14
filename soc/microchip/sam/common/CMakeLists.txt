# SPDX-FileCopyrightText: Copyright (c) 2025-2026 Microchip Technology Inc.
#
# SPDX-License-Identifier: Apache-2.0
#

if(CONFIG_SOC_FAMILY_MICROCHIP_SAMA5 OR CONFIG_SOC_FAMILY_MICROCHIP_SAMA7 OR
   CONFIG_SOC_FAMILY_MICROCHIP_SAM9)
  zephyr_include_directories(.)

  zephyr_sources_ifndef(CONFIG_SOC_SERIES_SAM9X6
    clk-generated.c
    clk-main.c
    clk-master.c
    clk-peripheral.c
    clk-programmable.c
    clk-system.c
    pmc.c
  )

  zephyr_sources(
    ${CONFIG_SOC_SERIES}.c
  )

  zephyr_sources_ifdef(CONFIG_SOC_SERIES_SAM9X7
    clk-sam9x60-pll.c
  )

  zephyr_sources_ifdef(CONFIG_SOC_FAMILY_MICROCHIP_SAMA5
    clk-sama5d2-pll.c
  )

  zephyr_sources_ifdef(CONFIG_SOC_FAMILY_MICROCHIP_SAMA7
    clk-sam9x60-pll.c
    delay.c
  )

  zephyr_sources_ifdef(CONFIG_SOC_SERIES_SAMA7G5
    clk-utmi.c
  )
endif()

if(CONFIG_ARM_CUSTOM_INTERRUPT_CONTROLLER)
  zephyr_sources(irq_aic.c)
endif()
