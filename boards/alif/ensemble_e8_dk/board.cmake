# Copyright (c) 2025 Alif Semiconductor
# SPDX-License-Identifier: Apache-2.0

if(NOT "$ENV{ALIF_SE_TOOLS_DIR}" STREQUAL ""
   AND CONFIG_BUILD_OUTPUT_BIN
   AND NOT CONFIG_BOOTLOADER_MCUBOOT
   AND (CONFIG_SOC_FAMILY_ENSEMBLE_RTSS_HP OR CONFIG_SOC_FAMILY_ENSEMBLE_RTSS_HE)
)
  set(jlink_file_arg "--hex-file=${PROJECT_BINARY_DIR}/${KERNEL_NAME}_atoc.hex")
endif()

if(CONFIG_SOC_AE822FA0E5597LS0_RTSS_HP)
  board_runner_args(jlink "--device=AE822FA0E5597LS0_M55_HP" "--speed=4000"
                    ${jlink_file_arg})
  set(alif_se_device AE822FA0E5597LS0_HP)
  board_runner_args(alif_flash "--device=${alif_se_device}")
endif()

if(CONFIG_SOC_AE822FA0E5597LS0_RTSS_HE)
  board_runner_args(jlink "--device=AE822FA0E5597LS0_M55_HE" "--speed=4000"
                    ${jlink_file_arg})
  set(alif_se_device AE822FA0E5597LS0_HE)
  board_runner_args(alif_flash "--device=${alif_se_device}")
endif()

if(CONFIG_SOC_AE822FA0E5597LS0_APSS)
  board_runner_args(jlink "--device=AE822FA0E5597LS0_A32_0" "--speed=4000")
  set(alif_se_device AE822FA0E5597LS0_A320)
  board_runner_args(alif_flash "--device=${alif_se_device}")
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

include(${ZEPHYR_BASE}/boards/common/alif_flash.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
