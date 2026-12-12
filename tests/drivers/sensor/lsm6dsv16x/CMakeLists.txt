# Copyright (c) 2026 Google LLC
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lsm6dsv16x_decoder)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/drivers/sensor/st/lsm6dsv16x
  ${ZEPHYR_BASE}/drivers/sensor/st/stmemsc
)
target_sources(app PRIVATE src/main.c)
