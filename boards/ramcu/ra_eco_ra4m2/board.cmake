# SPDX-FileCopyrightText: Copyright (c) 2027 Free SAS
# SPDX-License-Identifier: Apache-2.0
#
# Author: Vincent Jardin <vjardin@free.fr>

board_runner_args(rfp "--device=RA")
board_runner_args(jlink "--device=R7FA4M2AD")
board_runner_args(pyocd "--target=R7FA4M2AD")

include(${ZEPHYR_BASE}/boards/common/rfp.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
include(${ZEPHYR_BASE}/boards/common/pyocd.board.cmake)
