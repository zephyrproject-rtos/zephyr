# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
set(NO_QEMU_SERIAL_BT_SERVER 1)
include("${CMAKE_CURRENT_LIST_DIR}/../board_config.cmake")

find_package(Zephyr REQUIRED HINTS "$ENV{ZEPHYR_BASE}")
project(a2dp_sink_b2b)

target_sources(app PRIVATE
  "../src/test_a2dp_b2b.c"
)
