# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nordic Semiconductor ASA

cmake_minimum_required(VERSION 3.29.0)

set(EXTRA_CONF_FILE ${CMAKE_CURRENT_SOURCE_DIR}/preamble.conf)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/ignored_child)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(package_helper_preamble_add_subdirectory)

target_sources(app PRIVATE src/main.c)

include(${CMAKE_CURRENT_SOURCE_DIR}/post_configure.cmake)
