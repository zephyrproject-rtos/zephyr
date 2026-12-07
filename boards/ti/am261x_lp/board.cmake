# SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SOC_AM2612_R5F0_0)
  board_runner_args(openocd "--cmd-pre-init=am261x_select_core 0")
elseif(CONFIG_SOC_AM2612_R5F0_1)
  board_runner_args(openocd "--cmd-pre-init=am261x_select_core 1")
endif()

board_runner_args(openocd "--file-type=elf" "--cmd-reset-halt=am261x_load_init" "--no-halt")

include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
