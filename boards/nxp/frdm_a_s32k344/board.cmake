# Copyright 2023 NXP
# SPDX-License-Identifier: Apache-2.0

board_runner_args(jlink "--device=S32K344" "--reset-after-load")

include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
