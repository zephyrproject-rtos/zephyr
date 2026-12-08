# Copyright 2025 NXP
# SPDX-License-Identifier: Apache-2.0

zephyr_compile_options($<$<COMPILE_LANGUAGE:C>:$<TARGET_PROPERTY:compiler,warning_no_misleading_indentation>>)
zephyr_compile_options($<$<COMPILE_LANGUAGE:CXX>:$<TARGET_PROPERTY:compiler,warning_no_misleading_indentation>>)

zephyr_include_directories(.)

if(CONFIG_CPU_CORTEX_M)
  zephyr_linker_sources_ifdef(CONFIG_OPENAMP_RSC_TABLE SECTIONS ../../rsc_table.ld)
endif()

if(CONFIG_SOC_MIMX94398_A55)
  add_subdirectory(a55)
elseif(CONFIG_SOC_MIMX94398_M33)
  add_subdirectory(m33)
elseif(CONFIG_SOC_MIMX94398_M7_0)
  add_subdirectory(m7_0)
elseif(CONFIG_SOC_MIMX94398_M7_1)
  add_subdirectory(m7_1)
endif()

zephyr_library_sources_ifdef(CONFIG_SOC_IMX943_PM_MCORE pm_mcore.c)
zephyr_library_sources_ifdef(CONFIG_CPU_CORTEX_M7 mpu_regions.c)
