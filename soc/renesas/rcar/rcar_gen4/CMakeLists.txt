# Copyright (c) 2023 IoT.bzh
# Copyright (c) 2025 Renesas Electronics Corporation
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SOC_R8A779F0_R52 OR CONFIG_SOC_R8A779G0_R52)
  zephyr_include_directories(r52)
  zephyr_sources(r52/soc.c)
  zephyr_sources_ifdef(CONFIG_ARM_MPU r52/mpu_regions.c)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_a_r/scripts/linker.ld CACHE INTERNAL "")
elseif(CONFIG_SOC_R8A779F0_A55)
  zephyr_include_directories(a55)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm64/scripts/linker.ld CACHE INTERNAL "")
elseif(CONFIG_SOC_R8A779G0_A76)
  zephyr_include_directories(a76)
  set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm64/scripts/linker.ld CACHE INTERNAL "")
endif()
