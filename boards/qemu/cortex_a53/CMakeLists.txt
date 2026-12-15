# Copyright (c) 2026 Realtek Semiconductor Corp.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SOC_QEMU_CORTEX_A53_EXECUTION_STATE_AARCH32)
  # Build the AArch64 EL3 boot shim that downgrades the CPU to AArch32 EL1 and
  # enters Zephyr (see shim/shim.S). The shim is a separate boot image with a
  # different ELF machine type than Zephyr, so it must be built out-of-band with
  # the SDK's arm64 toolchain rather than this board's 32-bit Zephyr toolchain.
  # The commands run as a post-build step producing shim/shim.bin, which
  # board.cmake passes to QEMU via -bios.

  set(shim_src ${CMAKE_CURRENT_LIST_DIR}/shim)
  set(shim_build ${CMAKE_BINARY_DIR}/shim)
  file(MAKE_DIRECTORY ${shim_build})

  dt_chosen(zephyr_sram_path PROPERTY "zephyr,sram")
  dt_reg_addr(zephyr_load_address PATH "${zephyr_sram_path}")

  # The SDK maps each architecture to its triple in cmake/zephyr/gnu/target.cmake
  # (CROSS_COMPILE_TARGET_arm64) and installs it under gnu/<triple>/bin, the same
  # layout that file uses for CROSS_COMPILE.
  zephyr_get(ZEPHYR_SDK_INSTALL_DIR)
  if(NOT ZEPHYR_SDK_INSTALL_DIR OR NOT CROSS_COMPILE_TARGET_arm64)
    message(FATAL_ERROR
      "The qemu_cortex_a53/aarch32 variant builds an arm64 EL3 shim and needs the "
      "Zephyr SDK toolchain (TOOLCHAIN_VARIANT zephyr, ZEPHYR_SDK_INSTALL_DIR set).")
  endif()

  set(shim_triple ${CROSS_COMPILE_TARGET_arm64})
  set(shim_toolchain ${ZEPHYR_SDK_INSTALL_DIR}/gnu/${shim_triple}/bin/${shim_triple}-)

  if(NOT EXISTS "${shim_toolchain}gcc")
    message(FATAL_ERROR
      "arm64 shim compiler not found at '${shim_toolchain}gcc'. Check that the "
      "Zephyr SDK installs the ${CROSS_COMPILE_TARGET_arm64} toolchain.")
  endif()

  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND ${shim_toolchain}gcc -nostdlib -c
            -DZEPHYR_LOAD_ADDRESS=${zephyr_load_address}
            ${shim_src}/shim.S -o ${shim_build}/shim.o
    COMMAND ${shim_toolchain}ld -T ${shim_src}/shim.ld
            ${shim_build}/shim.o -o ${shim_build}/shim.elf
    COMMAND ${shim_toolchain}objcopy -O binary
            ${shim_build}/shim.elf ${shim_build}/shim.bin
  )
endif()
