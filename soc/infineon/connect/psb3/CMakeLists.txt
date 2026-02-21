# SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
# SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

zephyr_sources(soc.c)
zephyr_include_directories(.)

# PSB3 ROM boots a signed image whose 0x200-byte MCUboot-format header starts
# at 0x29000, with the image itself following at 0x29200. That ROM-booted image
# is MCUboot under sysbuild, or the application itself in a standalone
# (no-bootloader) build; both link at 0x29200 and get ROM-signed here. The
# application built to run under MCUboot is signed/booted by MCUboot instead,
# so it is excluded.
#
# --slot-size bounds the signable region for imgtool's fit check. With no
# --pad it does not grow the output, so it is set to the space from the start
# of the header to the end of the 1 MB RRAM (0x100000 - 0x29000 = 0xd7000).
if(NOT CONFIG_BOOTLOADER_MCUBOOT)
  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
        COMMAND ${PYTHON_EXECUTABLE} ${IMGTOOL} sign --version "0.0.0+0" --pad-header
          --erased-val 0 --hex-addr 0x32029000 --header-size 0x200
          --slot-size 0xd7000 ${ZEPHYR_BINARY_DIR}/${KERNEL_NAME}.hex ${ZEPHYR_BINARY_DIR}/${KERNEL_NAME}.hex
      )
endif()

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")
