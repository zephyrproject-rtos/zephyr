# Copyright 2024, 2026 NXP
# SPDX-License-Identifier: Apache-2.0

zephyr_sources_ifdef(CONFIG_MCXC_FLASH_CONFIG	flash_configuration.c)

zephyr_include_directories(.)

if(CONFIG_SOC_SERIES_MCXC4X)
  zephyr_sources(soc_mcxc454.c)
else()
  zephyr_sources(soc.c)
endif()

zephyr_sources_ifdef(CONFIG_PM power.c)

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")

zephyr_linker_sources_ifdef(CONFIG_MCXC_FLASH_CONFIG
  ROM_START
  SORT_KEY ${CONFIG_MCXC_FLASH_CONFIG_OFFSET}
  flash_config.ld
  )

# CMSIS SystemInit will disable watchdog unless instructed not to.
# Add a compiler definition here to leave watchdog untouched
# if this Kconfig is not set
zephyr_compile_definitions_ifndef(CONFIG_WDT_DISABLE_AT_BOOT DISABLE_WDOG=0)
