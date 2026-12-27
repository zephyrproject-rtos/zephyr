# SPDX-FileCopyrightText: Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
# SPDX-License-Identifier: Apache-2.0

# Set by sysbuild when it builds the loader (SB_CONFIG_EXT_FLASH_LOADER)
zephyr_get(EXT_FLASH_LOADER_DIR SYSBUILD LOCAL)
if(EXT_FLASH_LOADER_DIR)
  board_set_flasher_ifnset(ext_flash_loader)
  board_runner_args(ext_flash_loader "--loader-dir=${EXT_FLASH_LOADER_DIR}")
endif()
board_finalize_runner_args(ext_flash_loader)
