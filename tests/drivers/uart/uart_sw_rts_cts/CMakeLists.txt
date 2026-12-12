# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(uart_sw_rts_cts)

target_sources(app PRIVATE
  src/direct.c
  src/main.c
  src/shared.c
)
target_sources_ifdef(CONFIG_UART_ASYNC_API app PRIVATE
  src/async.c
  src/mode.c
)
