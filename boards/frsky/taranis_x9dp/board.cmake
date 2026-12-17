# Copyright (c) 2026 NBuiLe
# SPDX-License-Identifier: Apache-2.0

board_runner_args(dfu-util "--pid=0483:df11" "--alt=0" "--dfuse-address=0x08000000:leave")
include(${ZEPHYR_BASE}/boards/common/dfu-util.board.cmake)
