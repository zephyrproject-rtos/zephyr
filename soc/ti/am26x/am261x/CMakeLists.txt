# SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
# SPDX-License-Identifier: Apache-2.0

set(K3_COMMON_DIR ${ZEPHYR_BASE}/soc/ti/k3/common)

zephyr_include_directories(
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${K3_COMMON_DIR}/cortex_r
  ${K3_COMMON_DIR}/peripherals
)

zephyr_sources(
  ${K3_COMMON_DIR}/cortex_r/soc.c
  ${K3_COMMON_DIR}/peripherals/ctrl_partitions.c
)
zephyr_sources_ifdef(CONFIG_ARM_MPU ${K3_COMMON_DIR}/cortex_r/arm_mpu_regions.c)

set(SOC_LINKER_SCRIPT ${K3_COMMON_DIR}/cortex_r/linker.ld CACHE INTERNAL "")
