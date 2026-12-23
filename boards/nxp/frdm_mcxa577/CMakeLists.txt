#
# Copyright 2025 NXP
#
# SPDX-License-Identifier: Apache-2.0
#

zephyr_library()
zephyr_library_sources(board.c)

if(CONFIG_SOC_MCXA577_FLEXSPI_BOOT_HEADER)
  zephyr_library_sources(xip/flash_config.c)
  zephyr_linker_sources(ROM_START SORT_KEY 0 xip/boot_header.ld)
  zephyr_linker_section_configure(
    SECTION .rom_start
    INPUT ".flexspi_fcb"
    OFFSET ${CONFIG_SOC_MCXA577_FLEXSPI_BOOT_HEADER_FCB_OFFSET}
    KEEP
    PRIO 10
  )
endif()
