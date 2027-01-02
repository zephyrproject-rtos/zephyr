# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_UNIVERSAL_FLASH_LOADER)
  if(NOT DEFINED BOARD_FLASH_RUNNER)
    message(FATAL_ERROR "No flash runner set for loading universal flash loader on ${BOARD}")
  endif()
elseif(CONFIG_BOARD_HAS_FLASH_LOADER)
  board_set_flasher_ifnset(universal_flash_loader)
  board_finalize_runner_args(universal_flash_loader)
endif()
