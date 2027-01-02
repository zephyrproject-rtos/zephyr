# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_UNIVERSAL_FLASH_LOADER)
  board_set_flasher_ifnset(bflb_ram_loader)
  board_finalize_runner_args(bflb_ram_loader)
endif()

include(${ZEPHYR_BASE}/boards/common/universal_flash_loader.board.cmake)
