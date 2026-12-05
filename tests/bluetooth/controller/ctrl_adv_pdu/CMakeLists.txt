# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(bluetooth_ctrl_adv_pdu)

target_include_directories(testbinary
  PRIVATE
    include
    ${ZEPHYR_BASE}/tests/bluetooth/controller/mock_ctrl/include
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/include
    ${ZEPHYR_BASE}/subsys/bluetooth
    ${ZEPHYR_BASE}/subsys/bluetooth/controller
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic/lll
)

target_sources(testbinary
  PRIVATE
    src/main.c
    src/stubs.c
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/util/mem.c
    ${ZEPHYR_BASE}/subsys/bluetooth/controller/ll_sw/nordic/lll/lll_adv.c
)

# No devicetree on unit_testing, use the default XTAL startup time
target_compile_options(testbinary PRIVATE "-DDT_NODE_HAS_PROP(node,prop)=0")

# Radio event code of lll_adv.c is compiled without a radio HAL implementation
target_compile_options(testbinary PRIVATE
  -include zephyr/arch/common/ffs.h
  -Wno-unused-but-set-variable
)

# Only the PDU double buffer functions of lll_adv.c are under test, discard the
# unreferenced radio event functions.
target_compile_options(testbinary PRIVATE -ffunction-sections -fdata-sections)
target_link_options(testbinary PRIVATE -Wl,--gc-sections)

add_definitions(-include ztest.h)
