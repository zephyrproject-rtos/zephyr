# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(lib_os_cbprintf)

target_sources(testbinary PRIVATE main.c)

# The host C library does not provide the ISO C Annex K strnlen_s() that cbprintf uses
target_include_directories(testbinary SYSTEM PRIVATE ${ZEPHYR_BASE}/lib/libc/external/include)
target_sources(testbinary PRIVATE ${ZEPHYR_BASE}/lib/libc/common/source/string/strnlen_s.c)
