# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(stm32_ptp_output)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/ethernet/dwc_mac)
target_sources(app PRIVATE src/main.c)
if(EXPECT_FIXED_PPS)
  target_compile_definitions(app PRIVATE EXPECT_FIXED_PPS=1)
endif()
