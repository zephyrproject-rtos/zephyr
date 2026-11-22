# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(shell_websocket_send_retry)

# Include the shell websocket backend private header for the retry helper.
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/shell/backends)
target_sources(app PRIVATE src/main.c)
