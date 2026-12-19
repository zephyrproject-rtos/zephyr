# Copyright (c) 2024 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

if(SB_CONFIG_VPR_LAUNCHER)
  set(launcher_core "cpuapp")
  string(REPLACE "/" ";" launcher_quals ${BOARD_QUALIFIERS})
  list(LENGTH launcher_quals launcher_quals_len)
  list(GET launcher_quals 0 launcher_soc)
  list(GET launcher_quals 1 launcher_vpr)

  string(REPLACE "cpu" "" launcher_vpr ${launcher_vpr})

  if(launcher_quals_len EQUAL 3)
    list(GET launcher_quals 2 launcher_variant)
    set(launcher_vpr ${launcher_vpr}-${launcher_variant})
  endif()

  string(CONCAT launcher_board ${BOARD} "/" ${launcher_soc} "/" ${launcher_core})

  set(image "vpr_launcher")

  ExternalZephyrProject_Add(
    APPLICATION ${image}
    SOURCE_DIR ${ZEPHYR_BASE}/samples/basic/minimal
    BOARD ${launcher_board}
    BOARD_REVISION ${BOARD_REVISION}
  )

  string(CONCAT launcher_snippet "nordic-" ${launcher_vpr})

  sysbuild_cache_set(VAR ${image}_SNIPPET APPEND REMOVE_DUPLICATES ${launcher_snippet})

  # A VPR image that does not execute from non-volatile memory generates a C array from its
  # zephyr.bin. The launcher compiles it in and the VPR image is not flashed on its own.
  include(${CMAKE_CURRENT_LIST_DIR}/common/vpr/sysbuild.cmake)
  nrf_vpr_launcher_embed_image(LAUNCHER ${image} VPR ${DEFAULT_IMAGE})
else()
  # VPR images added by the application, e.g. by its sysbuild.cmake, are embedded in the
  # application (the application is the VPR launcher).
  include(${CMAKE_CURRENT_LIST_DIR}/common/vpr/sysbuild.cmake)
  nrf_vpr_launcher_embed_added_images(LAUNCHER ${DEFAULT_IMAGE})
endif()

if(SB_CONFIG_NRF_GENERATE_UICR)
  include(${CMAKE_CURRENT_LIST_DIR}/common/uicr/sysbuild.cmake)
endif()

if(SB_CONFIG_SOC_NRF71_GENERATE_UICR)
  include(${CMAKE_CURRENT_LIST_DIR}/nrf71/uicr/sysbuild.cmake)
endif()
