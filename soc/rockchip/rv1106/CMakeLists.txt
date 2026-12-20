# Copyright 2026 Patryk Koscik
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)

if(CONFIG_SOC_RV1106_CA7)
  zephyr_sources(soc.c)

  zephyr_sources_ifdef(
    CONFIG_ARM_AARCH32_MMU
    mmu_regions.c
  )

  set(SOC_LINKER_SCRIPT
    ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_a_r/scripts/linker.ld
    CACHE INTERNAL ""
  )
elseif(CONFIG_SOC_RV1106_SCR1)
  zephyr_sources(
    ${ZEPHYR_BASE}/soc/common/riscv-privileged/soc_irq.S
    ${ZEPHYR_BASE}/soc/common/riscv-privileged/vector.S
    soc_scr1.c
  )

  set(SOC_LINKER_SCRIPT
    ${ZEPHYR_BASE}/include/zephyr/arch/riscv/common/linker.ld
    CACHE INTERNAL ""
  )
endif()
