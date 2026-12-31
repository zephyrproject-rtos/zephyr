# SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(native_sim_dual_stack)

target_sources(app PRIVATE src/main.c)
target_sources(native_simulator INTERFACE src/host.c)
target_compile_options(native_simulator INTERFACE -D_GNU_SOURCE)
set_property(TARGET native_simulator APPEND PROPERTY HOSTCALL_HEADERS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/host.h"
)
