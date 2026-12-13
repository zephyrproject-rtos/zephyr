# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbs_accounting)

target_include_directories(testbinary PRIVATE ${ZEPHYR_BASE}/kernel/include)
target_sources(testbinary PRIVATE main.c ${ZEPHYR_BASE}/kernel/cbs_accounting.c)
