# Copyright (c) 2025 Alif Semiconductor
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SOC_AE822FA0E5597LS0_RTSS_HP)
  board_runner_args(jlink "--device=AE822FA0E5597LS0_M55_HP" "--speed=4000")
  set(alif-gen-toc_SE_DEVICE AE822FA0E5597LS0_HP)
  board_runner_args(alif_flash "--device=${alif-gen-toc_SE_DEVICE}")
endif()

if(CONFIG_SOC_AE822FA0E5597LS0_RTSS_HE)
  board_runner_args(jlink "--device=AE822FA0E5597LS0_M55_HE" "--speed=4000")
  set(alif-gen-toc_SE_DEVICE AE822FA0E5597LS0_HE)
  board_runner_args(alif_flash "--device=${alif-gen-toc_SE_DEVICE}")
endif()

if(CONFIG_SOC_AE822FA0E5597LS0_APSS)
  board_runner_args(jlink "--device=AE822FA0E5597LS0_A32_0" "--speed=4000")
  board_runner_args(alif_flash "--device=AE822FA0E5597LS0_A320")
endif()

if(CONFIG_SOC_AE612FA0E5597LS0_RTSS_HP)
  board_runner_args(jlink "--device=AE612FA0E5597LS0_M55_HP" "--speed=4000")
endif()

if(CONFIG_SOC_AE612FA0E5597LS0_RTSS_HE)
  board_runner_args(jlink "--device=AE612FA0E5597LS0_M55_HE" "--speed=4000")
endif()

if(CONFIG_SOC_AE402FA0E5597LE0_RTSS_HP)
  board_runner_args(jlink "--device=AE402FA0E5597LS0_M55_HP" "--speed=4000")
endif()

if(CONFIG_SOC_AE402FA0E5597LE0_RTSS_HE)
  board_runner_args(jlink "--device=AE402FA0E5597LS0_M55_HE" "--speed=4000")
endif()

# Include the alif-gen-toc package, to enable flashing generated toc files
# with JLink
if(DEFINED ENV{ALIF_SE_TOOLS_DIR})
  find_package(alif-gen-toc
    PATHS ${ZEPHYR_BASE}/soc/alif/common/alif_gen_toc
    NO_CMAKE_PATH
    NO_CMAKE_ENVIRONMENT_PATH
    NO_SYSTEM_ENVIRONMENT_PATH
    NO_CMAKE_PACKAGE_REGISTRY
    NO_CMAKE_SYSTEM_PATH
    NO_CMAKE_SYSTEM_PACKAGE_REGISTRY
  )
endif()

include(${ZEPHYR_BASE}/boards/common/alif_flash.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
