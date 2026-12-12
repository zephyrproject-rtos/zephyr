# Copyright (c) 2026 Norik Systems
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_BOARD_DECT_NR_PLUS_USB_DONGLE_NRF9151 OR CONFIG_BOARD_DECT_NR_PLUS_USB_DONGLE_NRF9151_NS)
  if(CONFIG_BUILD_WITH_TFM)
    set(TFM_PUBLIC_KEY_FORMAT "full")
  endif()

  if(CONFIG_TFM_FLASH_MERGED_BINARY)
    set_property(TARGET runners_yaml_props_target PROPERTY hex_file tfm_merged.hex)
  endif()

  board_runner_args(pyocd "--target=nrf91")

  include(${ZEPHYR_BASE}/boards/common/pyocd.board.cmake)
elseif(CONFIG_BOARD_DECT_NR_PLUS_USB_DONGLE_RP2040)
  board_runner_args(uf2 "--board-id=RPI-RP2")

  include(${ZEPHYR_BASE}/boards/common/uf2.board.cmake)
endif()
