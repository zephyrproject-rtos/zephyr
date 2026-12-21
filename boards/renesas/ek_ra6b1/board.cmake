# SPDX-FileCopyrightText: 2026 Renesas Electronics Corporation
# SPDX-License-Identifier: Apache-2.0

set(jlinkscriptfile ${CMAKE_CURRENT_LIST_DIR}/support/ra6b1.JLinkScript)

board_runner_args(jlink "--device=R7KA6B1BG")
board_runner_args(jlink "--tool-opt=-JLinkScriptFile ${jlinkscriptfile}")

# keep first
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
