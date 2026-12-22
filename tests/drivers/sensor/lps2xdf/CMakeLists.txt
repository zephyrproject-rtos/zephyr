# Copyright (c) 2027 STMicroelectronics
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lps2xdf_instances)

target_sources(app PRIVATE
  src/main.c
  src/lps2xdf_emul.c
)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/drivers/sensor/st/lps2xdf
  ${ZEPHYR_BASE}/drivers/sensor/st/stmemsc
)
