# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(txtime_stop)

set(sample_dir ${ZEPHYR_BASE}/samples/net/sockets/txtime)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/ip)

target_sources(app PRIVATE
  src/main.c
  ${sample_dir}/src/main.c
)

set_source_files_properties(${sample_dir}/src/main.c
  PROPERTIES COMPILE_DEFINITIONS main=txtime_main)

include(${ZEPHYR_BASE}/samples/net/common/common.cmake)

include(../stop_common/stop_wraps.cmake)
