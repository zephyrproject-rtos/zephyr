# SPDX-FileCopyrightText: Copyright (c) 2026 TOKITA Hiroshi
# SPDX-License-Identifier: Apache-2.0

dt_chosen(flash_path PROPERTY "zephyr,flash")
dt_chosen(sram_path PROPERTY "zephyr,sram")
dt_chosen(code_partition_path PROPERTY "zephyr,code-partition")
dt_prop(flash_compat PATH "${flash_path}" PROPERTY compatible)
dt_prop(sram_compat PATH "${sram_path}" PROPERTY compatible)

# west flash can only write the external SPI flash of the board.
dt_nodelabel(spiflash_path NODELABEL "spiflash")

# The code lives in the code partition, or in the flash node without one.
set(code_in_spiflash FALSE)
if(spiflash_path)
  if(CONFIG_USE_DT_CODE_PARTITION AND code_partition_path)
    string(FIND "${code_partition_path}" "${spiflash_path}/" idx)
    if(idx EQUAL 0)
      set(code_in_spiflash TRUE)
    endif()
  elseif("${flash_path}" STREQUAL "${spiflash_path}")
    set(code_in_spiflash TRUE)
  endif()
endif()

if(NOT CONFIG_XIP OR "andestech,ilm" IN_LIST flash_compat)
  # The image runs from RAM or ILM: OpenOCD loads the ELF directly.
  set(OPENOCD_USE_LOAD_IMAGE YES)
  board_runner_args(openocd --file-type=elf)
  if("andestech,ilm" IN_LIST flash_compat OR "andestech,dlm" IN_LIST sram_compat)
    # The AE350 local memories must be enabled before OpenOCD loads into them.
    board_runner_args(openocd
      --cmd-pre-init "ae350_configure_local_memory"
      --cmd-pre-init-flash "ae350_configure_local_memory"
      --cmd-reset-halt "reset init"
    )
  endif()
  # Flashing resets the target and reloads the image anyway, so it may reset
  # a SoC whose hart stopped answering. Attaching or debugging never does.
  board_runner_args(openocd --cmd-pre-init-flash "ae350_enable_recovery")
elseif(code_in_spiflash)
  # XIP from external SPI flash: the firmware area starts at this offset.
  if(DEFINED ENV{TANG_MEGA_138K_PRO_DOCK_FLASH_OFFSET})
    set(flash_offset "$ENV{TANG_MEGA_138K_PRO_DOCK_FLASH_OFFSET}")
  else()
    set(flash_offset 0x600000)
  endif()

  if(CONFIG_FLASH_USES_MAPPED_PARTITION)
    dt_reg_addr(code_partition_addr PATH "${code_partition_path}")
    dt_reg_addr(flash_addr PATH "${flash_path}")
    math(EXPR flash_offset "${flash_offset} + ${code_partition_addr} - ${flash_addr}"
      OUTPUT_FORMAT HEXADECIMAL
    )
  elseif(CONFIG_FLASH_LOAD_OFFSET)
    math(EXPR flash_offset "${flash_offset} + ${CONFIG_FLASH_LOAD_OFFSET}"
      OUTPUT_FORMAT HEXADECIMAL
    )
  endif()

  board_runner_args(openfpgaloader
    --board tangmega138k
    --external-flash
    --offset=${flash_offset}
    --verify
  )
  board_runner_args(openocd --no-load)

  include(${ZEPHYR_BASE}/boards/common/openfpgaloader.board.cmake)
else()
  # Anything else, such as a LiteX boot ROM in the bitstream, cannot be written.
  board_set_flasher_ifnset(misc-flasher)
  board_finalize_runner_args(misc-flasher
    ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_LIST_DIR}/support/unsupported_flash.cmake
  )
  board_runner_args(openocd --no-load)
endif()

include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
