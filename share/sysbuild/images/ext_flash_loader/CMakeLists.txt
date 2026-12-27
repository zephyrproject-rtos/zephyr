# SPDX-FileCopyrightText: Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
# SPDX-License-Identifier: Apache-2.0

if(SB_CONFIG_EXT_FLASH_LOADER)
  # BUILD_ONLY: west flash must not write the loader to the board
  ExternalZephyrProject_Add(
    APPLICATION ext_flash_loader
    SOURCE_DIR ${ZEPHYR_BASE}/subsys/ext_flash_loader
    BUILD_ONLY true
  )

  # Tell the application where the loader is, for its west runner
  ExternalProject_Get_Property(ext_flash_loader BINARY_DIR)
  set(${DEFAULT_IMAGE}_EXT_FLASH_LOADER_DIR ${BINARY_DIR}
      CACHE INTERNAL "Build directory of the external flash loader"
  )
endif()
