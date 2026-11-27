#
# Copyright 2026 NXP
#
# SPDX-License-Identifier: Apache-2.0
#

if(CONFIG_SOC_MCXN947T_CPU0 OR CONFIG_SECOND_CORE_MCUX)
  board_runner_args(jlink "--device=MCXN947T_M33_0" "--reset-after-load")
  board_runner_args(linkserver "--device=MCXN947T:FRDM-MCXN947T")
  if(CONFIG_SECOND_CORE_MCUX)
    board_runner_args(linkserver "--core=all")
  else()
    board_runner_args(linkserver "--core=cm33_core0")
  endif()
  board_runner_args(linkserver "--override=/device/memory/1/flash-driver=MCXN9xx_S.cfx")
  board_runner_args(linkserver "--override=/device/memory/1/location=0x10000000")
  board_runner_args(linkserver "--override=/device/memory/-={\"location\":\"0x30000000\",\
                               \"size\":\"0x00060000\",\"type\":\"RAM\"}")
  board_runner_args(linkserver "--override=/device/memory/-={\"location\":\"0x30060000\",\
                               \"size\":\"0x00008000\",\"type\":\"RAM\"}")
  board_runner_args(linkserver "--override=/device/memory/-={\"location\":\"0x50000000\",\
                               \"size\":\"0x00140000\",\"type\":\"RAM\"}")
elseif(CONFIG_SOC_MCXN947T_CPU1)
  board_runner_args(jlink "--device=MCXN947T_M33_1" "--reset-after-load")
  board_runner_args(linkserver "--device=MCXN947T:FRDM-MCXN947T")
  board_runner_args(linkserver "--core=cm33_core1")
endif()

include(${ZEPHYR_BASE}/boards/common/linkserver.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)

if(CONFIG_BUILD_WITH_TFM)
  set_property(TARGET runners_yaml_props_target PROPERTY hex_file tfm_merged.hex)
endif()
