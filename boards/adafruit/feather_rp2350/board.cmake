# SPDX-FileCopyrightText: 2026 Matias Lopez, Iomico
# SPDX-License-Identifier: Apache-2.0

if("${RPI_PICO_DEBUG_ADAPTER}" STREQUAL "")
  set(RPI_PICO_DEBUG_ADAPTER "cmsis-dap")
endif()

board_runner_args(openocd --cmd-pre-init "source [find interface/${RPI_PICO_DEBUG_ADAPTER}.cfg]")
board_runner_args(openocd --cmd-pre-init "source [find target/rp2350.cfg]")

# The adapter speed is expected to be set by interface configuration.
# The Raspberry Pi's OpenOCD fork doesn't, so match their documentation at
# https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html#debugging-with-swd
board_runner_args(openocd --cmd-pre-init "set_adapter_speed_if_not_set 5000")

# Initialize the RP2350 redundancy coprocessor after `reset halt` so the
# firmware can call bootrom code (requires the Raspberry Pi OpenOCD fork).
board_runner_args(openocd --gdb-pre-debug "monitor reset init")

board_runner_args(jlink "--device=RP2350_M33_0")
board_runner_args(probe-rs "--chip=RP235x")
board_runner_args(pyocd "--target=rp2350")
board_runner_args(uf2 "--board-id=RP2350")

board_set_flasher_ifnset(uf2)
board_set_debugger_ifnset(openocd)

# zephyr-keep-sorted-start
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
include(${ZEPHYR_BASE}/boards/common/probe-rs.board.cmake)
include(${ZEPHYR_BASE}/boards/common/pyocd.board.cmake)
include(${ZEPHYR_BASE}/boards/common/uf2.board.cmake)
# zephyr-keep-sorted-stop
