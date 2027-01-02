# Copyright (c) 2025-2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

board_runner_args(openocd --cmd-pre-init "source [find target/bl616.cfg]")

board_runner_args(openocd --file-type=elf --no-load)
board_runner_args(openocd --gdb-init "set print asm-demangle on")
board_runner_args(openocd --gdb-init "mem 0x90000000 0x90020000 ro")
board_runner_args(openocd --gdb-init "mem 0xA0000000 0xA8000000 ro")
include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)

# Default correct dev-id, still overridable.
board_runner_args(bflb_flash_command --chipname bl616 --dev-id /dev/ttyACM1)
include(${ZEPHYR_BASE}/boards/common/bflb_flash_command.board.cmake)

board_set_flasher(bflb_flash_command)
