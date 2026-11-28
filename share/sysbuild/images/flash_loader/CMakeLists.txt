# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

if(SB_CONFIG_FLASH_LOADER_PATH)
  ExternalZephyrProject_Add(
    APPLICATION ${SB_CONFIG_FLASH_LOADER_NAME}
    SOURCE_DIR ${SB_CONFIG_FLASH_LOADER_PATH}
    APP_TYPE FLASH_LOADER
  )

  # Before the main image
  sysbuild_add_dependencies(CONFIGURE ${DEFAULT_IMAGE} ${SB_CONFIG_FLASH_LOADER_NAME})
  sysbuild_add_dependencies(FLASH ${DEFAULT_IMAGE} ${SB_CONFIG_FLASH_LOADER_NAME})

  # Before the bootloader
  if(SB_CONFIG_BOOTLOADER_MCUBOOT)
    set(image mcuboot)
    sysbuild_add_dependencies(CONFIGURE ${image} ${SB_CONFIG_FLASH_LOADER_NAME})
    sysbuild_add_dependencies(FLASH ${image} ${SB_CONFIG_FLASH_LOADER_NAME})
  endif()

  # Before the firmware loader
  if(SB_CONFIG_FIRMWARE_LOADER_IMAGE_SMP_SVR)
    sysbuild_add_dependencies(CONFIGURE ${SB_CONFIG_FIRMWARE_LOADER_IMAGE_NAME}
      ${SB_CONFIG_FLASH_LOADER_NAME})
    sysbuild_add_dependencies(FLASH ${SB_CONFIG_FIRMWARE_LOADER_IMAGE_NAME}
      ${SB_CONFIG_FLASH_LOADER_NAME})
  endif()

endif()
