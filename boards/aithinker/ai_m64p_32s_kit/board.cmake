# Copyright (c) 2024-2025 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

board_runner_args(universal_flash_loader --dev-id /dev/ttyUSB0)
include(${ZEPHYR_BASE}/boards/common/bflb_ram_loader.board.cmake)

board_runner_args(bflb_flash_command --chipname bl616cl)
include(${ZEPHYR_BASE}/boards/common/bflb_flash_command.board.cmake)

board_runner_args(openocd --cmd-pre-init "source [find target/bl616.cfg]")

board_runner_args(openocd --file-type=elf --no-load)
board_runner_args(openocd --gdb-init "set print asm-demangle on")
board_runner_args(openocd --gdb-init "mem 0x90000000 0x90040000 ro")
board_runner_args(openocd --gdb-init "mem 0x80000000 0x88000000 ro")
include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
