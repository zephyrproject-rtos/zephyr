# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(latmon)

target_sources(app PRIVATE src/main.c)

include(../../socket/stop_common/stop_wraps.cmake)

target_link_options(app PUBLIC "LINKER:--wrap=z_impl_k_poll")
