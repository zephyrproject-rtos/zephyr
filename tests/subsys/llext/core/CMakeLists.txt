# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

# Configuration files, board overlays, Kconfig and sources are shared by all
# the LLEXT test suites and live in the parent directory.
set(APPLICATION_CONFIG_DIR ${CMAKE_CURRENT_LIST_DIR}/..)
set(KCONFIG_ROOT ${CMAKE_CURRENT_LIST_DIR}/../Kconfig)
# The test syscalls are declared in the shared sources, outside of
# APPLICATION_SOURCE_DIR.
list(APPEND SYSCALL_INCLUDE_DIRS ${CMAKE_CURRENT_LIST_DIR}/../src)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(llext_test)

include(${CMAKE_CURRENT_LIST_DIR}/../llext.cmake)
