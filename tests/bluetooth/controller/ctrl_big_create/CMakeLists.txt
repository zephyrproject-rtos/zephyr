# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(bluetooth_ctrl_big_create)

target_include_directories(testbinary PRIVATE
  ${ZEPHYR_BASE}/tests/bluetooth/controller/mock_ctrl/include
  ${ZEPHYR_BASE}/subsys/bluetooth
  ${ZEPHYR_BASE}/subsys/bluetooth/controller
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/include
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw
  ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic
  ${ZEPHYR_BASE}/subsys/bluetooth/crypto
)

target_sources(testbinary
  PRIVATE
    src/main.c
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/util/mem.c
)
