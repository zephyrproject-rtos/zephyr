# SPDX-License-Identifier: Apache-2.0

board_runner_args(bossac "--reset-to-bootloader" "--no-reset")
include(${ZEPHYR_BASE}/boards/common/bossac.board.cmake)

board_runner_args(jlink "--device=atsam3x8e" "--speed=4000" "--reset-after-load")
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
