# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(peripheral_gatt_write)

FILE(GLOB app_sources src/*.c ../central_gatt_write/src/gatt_write_common.c)
target_sources(app PRIVATE
  ${app_sources}
  )

zephyr_library_include_directories(
  ${ZEPHYR_BASE}/samples/bluetooth
  ${ZEPHYR_BASE}/samples/bluetooth/central_gatt_write/src
)

if(CONFIG_BT_LL_SW_SPLIT AND CONFIG_CODE_DATA_RELOCATION_SRAM)
  zephyr_code_relocate(LIBRARY subsys__bluetooth__controller__ll_sw__nordic LOCATION RAM NOKEEP)

  # Controller code outside the Nordic LLL used by the radio, radio timer and LLL handlers,
  # channel selection and mayfly, and by the ticker
  set(ctlr_dir ${ZEPHYR_BASE}/subsys/bluetooth/controller)
  zephyr_code_relocate(FILES
    ${ctlr_dir}/ll_sw/shared/lll/lll_chan.c
    ${ctlr_dir}/util/util.c
    ${ctlr_dir}/util/mayfly.c
    ${ctlr_dir}/util/memq.c
    ${ctlr_dir}/ticker/ticker.c
    LOCATION RAM NOKEEP)
endif()
