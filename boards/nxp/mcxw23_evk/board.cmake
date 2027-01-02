# Copyright 2025-2026 NXP
# SPDX-License-Identifier: Apache-2.0

string(TOUPPER "${CONFIG_SOC}" device)
board_runner_args(linkserver "--device=${device}:MCXW23-EVK")
board_runner_args(jlink "--device=${device}" "--reset-after-load")
board_runner_args(pyocd "--target=${CONFIG_SOC}")

include(${ZEPHYR_BASE}/boards/common/linkserver.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
include(${ZEPHYR_BASE}/boards/common/pyocd.board.cmake)
