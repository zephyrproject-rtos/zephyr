# Copyright (c) 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(bluetooth_ras_rrsp)

set(RAS_SRC ${ZEPHYR_BASE}/subsys/bluetooth/services/ras)
set(RAS_MOCKS ${ZEPHYR_BASE}/tests/bluetooth/ras/mocks)

target_include_directories(testbinary PRIVATE
  ${RAS_SRC}
  ${RAS_MOCKS}
  ${ZEPHYR_BASE}/subsys/bluetooth
  src
)

# Same value as ztest.h, needed when a Bluetooth header is included before ztest.h
target_compile_definitions(testbinary PRIVATE ARCH_STACK_PTR_ALIGN=8)
# SHELL: keeps CMake from dropping this -T as a duplicate of the one in unittest.cmake
target_link_options(testbinary PRIVATE "SHELL:-T ${RAS_MOCKS}/iterable_sections.ld")

target_sources(testbinary PRIVATE
  src/main.c
  src/mocks.c
  src/uut.c
  ${RAS_MOCKS}/kernel_mocks.c
  ${RAS_SRC}/ras_codec.c
  ${ZEPHYR_BASE}/lib/net_buf/buf_simple.c
  ${ZEPHYR_BASE}/subsys/logging/log_minimal.c
)
