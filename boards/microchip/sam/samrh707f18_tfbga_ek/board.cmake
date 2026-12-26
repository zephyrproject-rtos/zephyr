# SPDX-FileCopyrightText: Copyright (c) 2026 CisLunar Industries
# SPDX-License-Identifier: Apache-2.0

# Microchip's CMSIS pack (SAMRH707_DFP) only has a revision A device, which works for revision B too
board_runner_args(pyocd "--target=atsamrh707f18a" "--frequency=2000000")

include(${ZEPHYR_BASE}/boards/common/pyocd.board.cmake)
