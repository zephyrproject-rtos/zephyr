# SPDX-FileCopyrightText: Copyright (c) 2026 TOKITA Hiroshi
# SPDX-License-Identifier: Apache-2.0

dt_chosen(flash_path PROPERTY "zephyr,flash")
dt_nodelabel(boot_rom_path NODELABEL "boot_rom")

if(NOT CONFIG_XIP)
  # Non-XIP images are loaded directly into RAM by OpenOCD.
  set(OPENOCD_USE_LOAD_IMAGE YES)
  board_runner_args(openocd --file-type=elf)
elseif(boot_rom_path AND "${flash_path}" STREQUAL "${boot_rom_path}")
  # The LiteX boot ROM is read-only, so make "west flash" report it.
  # OpenOCD is still used to attach to the target.
  board_set_flasher_ifnset(misc-flasher)
  board_finalize_runner_args(misc-flasher
    ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_LIST_DIR}/support/boot_rom_flash.cmake
  )
  board_runner_args(openocd --no-load)
else()
  if(DEFINED ENV{TANG_MEGA_138K_PRO_DOCK_FLASH_OFFSET})
    set(BOARD_FLASH_FIRMWARE_OFFSET "$ENV{TANG_MEGA_138K_PRO_DOCK_FLASH_OFFSET}")
  else()
    set(BOARD_FLASH_FIRMWARE_OFFSET 0x600000)
  endif()
  math(EXPR BOARD_FLASH_FIRMWARE_OFFSET_VALUE "${BOARD_FLASH_FIRMWARE_OFFSET}"
    OUTPUT_FORMAT HEXADECIMAL
  )

  if(CONFIG_FLASH_USES_MAPPED_PARTITION)
    dt_chosen(code_partition_path PROPERTY "zephyr,code-partition")
    dt_reg_addr(code_partition_addr PATH "${code_partition_path}")
    dt_reg_addr(flash_addr PATH "${flash_path}")
    math(EXPR flash_offset
      "${BOARD_FLASH_FIRMWARE_OFFSET_VALUE} + ${code_partition_addr} - ${flash_addr}"
      OUTPUT_FORMAT HEXADECIMAL
    )
  elseif(CONFIG_FLASH_LOAD_OFFSET)
    math(EXPR flash_offset "${BOARD_FLASH_FIRMWARE_OFFSET_VALUE} + ${CONFIG_FLASH_LOAD_OFFSET}"
      OUTPUT_FORMAT HEXADECIMAL
    )
  else()
    set(flash_offset ${BOARD_FLASH_FIRMWARE_OFFSET_VALUE})
  endif()

  board_runner_args(openfpgaloader
    --board tangmega138k
    --external-flash
    --offset=${flash_offset}
    --verify
  )
  board_runner_args(openocd --no-load)

  include(${ZEPHYR_BASE}/boards/common/openfpgaloader.board.cmake)
endif()

include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
