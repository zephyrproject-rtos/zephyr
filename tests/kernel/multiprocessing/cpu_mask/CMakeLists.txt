# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cpu_mask)

if(CPU_MASK_HELPERS)
  target_sources(app PRIVATE src/cpu_mask_helpers.c)
else()
  target_sources(app PRIVATE src/main.c)
endif()

if(EXPECT_DEFAULT_SINGLE_CPU)
  target_compile_definitions(app PRIVATE EXPECT_DEFAULT_SINGLE_CPU)
endif()

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/kernel/include
  ${ZEPHYR_BASE}/arch/${ARCH}/include
  )
