# Copyright (c) 2026 Analog Devices, Inc.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_QEMU_TARGET)
  set(SUPPORTED_EMU_PLATFORMS qemu)
  set(QEMU_BINARY_SUFFIX aarch64)
  set(QEMU_MACH raspi4b)
  # First serial argument is connected to UART0, but we use UART1.
  # Send first serial output to a file
  set(QEMU_SERIAL -serial file:${CMAKE_BINARY_DIR}/uart0.log)

  set(QEMU_BOARD_FLAGS
    -machine ${QEMU_MACH}
    ${QEMU_SERIAL}
  )

  include(${ZEPHYR_BASE}/boards/common/qemu.board.cmake)
endif()
