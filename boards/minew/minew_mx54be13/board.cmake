# Copyright (c) 2026 The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

board_runner_args(openocd "--cmd-load=nrf54l_load" "--cmd-erase=nrf54l_mass_erase"
                  "--cmd-verify=verify_image" -c "targets nrf54lm20a.cpu")
board_runner_args(jlink "--device=nRF54LM20A_M33" "--speed=4000")

include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
include(${ZEPHYR_BASE}/boards/common/nrfutil.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
