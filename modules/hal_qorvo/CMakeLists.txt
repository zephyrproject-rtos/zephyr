# Copyright (c) 2026 A Blue Thing In The Cloud S.L.U.
# SPDX-License-Identifier: Apache-2.0

if(CONFIG_DW3110)
  set(hal_dir ${ZEPHYR_HAL_QORVO_MODULE_DIR})
  zephyr_library_named(qorvo_dw3xxx_hal)
  zephyr_library_sources(
    ${hal_dir}/platform/deca_compat.c
    ${hal_dir}/dwt_uwb_driver/deca_interface.c
    ${hal_dir}/dwt_uwb_driver/deca_rsl.c
    ${hal_dir}/dwt_uwb_driver/lib/qmath/src/qmath.c
    ${hal_dir}/dwt_uwb_driver/dw3000/dw3000_device.c
  )
  zephyr_library_include_directories(
    ${hal_dir}/platform
    ${hal_dir}/dwt_uwb_driver
    ${hal_dir}/dwt_uwb_driver/lib/qmath/include
  )
  zephyr_library_compile_definitions(
    CONFIG_DW3000_CHIP_DW3720=0
  )
endif()
