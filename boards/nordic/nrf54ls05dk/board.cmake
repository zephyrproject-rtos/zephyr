# Copyright (c) 2025 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_SOC_NRF54LS05A_CPUAPP)
  board_runner_args(jlink "--device=NRF54LS05A_M33" "--speed=4000")
elseif(CONFIG_SOC_NRF54LS05B_CPUAPP)
  board_runner_args(jlink "--device=NRF54LS05B_M33" "--speed=4000")
endif()

include(${ZEPHYR_BASE}/boards/common/nrfutil.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
