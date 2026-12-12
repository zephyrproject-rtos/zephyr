# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(debug_coredump_threads)

target_sources(app PRIVATE src/main.c)
target_sources_ifdef(CONFIG_DEBUG_COREDUMP_BACKEND_IN_MEMORY app PRIVATE src/thread_order.c)
