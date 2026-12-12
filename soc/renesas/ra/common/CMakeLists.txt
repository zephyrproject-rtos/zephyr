# Copyright (c) 2025 Renesas Electronics Corporation
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)
zephyr_include_directories(${ZEPHYR_BASE}/drivers)

# Let SystemInit() be called in place of soc_reset_hook() by default.
zephyr_linker_symbol(SYMBOL soc_reset_hook EXPR "@SystemInit@")

# CMake linker generator path (used by IAR and, when enabled, for GCC).
if(CONFIG_CMAKE_LINKER_GENERATOR)
  if(CONFIG_USE_RA_FSP_DTC)
    zephyr_linker_section(NAME .fsp_dtc_vector_table GROUP RAM)
    zephyr_linker_section_configure(SECTION .fsp_dtc_vector_table KEEP INPUT ".fsp_dtc_vector_table*")
  endif()

  # FSP places version info in a dedicated .version section, mapped into .rodata
  zephyr_linker_section_configure(SECTION .rodata KEEP INPUT ".version")

# Classic LD template path.
elseif(CONFIG_LD_LINKER_TEMPLATE)
  zephyr_linker_sources(SECTIONS platform_init.ld)
  zephyr_linker_sources(SECTIONS ram_sections.ld)
  zephyr_linker_sources(RODATA fsp_version.ld)

endif()

zephyr_sources(soc.c)
zephyr_sources_ifdef(CONFIG_SOC_RA_PM power.c)
zephyr_sources_ifdef(CONFIG_POWEROFF poweroff.c)

if(NOT CONFIG_ETH_RENESAS_RA_USE_NS_BUF)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")
endif()
