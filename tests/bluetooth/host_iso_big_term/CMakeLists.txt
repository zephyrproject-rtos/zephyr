# Copyright (c) 2026 Jose M. Requena Plens
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../common/fake_hci)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(host_iso_big_term)

target_sources(app PRIVATE
  src/common.c
  src/sync_receiver.c
)

add_subdirectory(${ZEPHYR_BASE}/tests/bluetooth/common/fake_hci fake_hci)
target_link_libraries(app PRIVATE fake_hci)

# For a test to run another thread while bt_iso_big_sync() allocates a BIS
target_link_options(app PUBLIC -Wl,--wrap=bt_conn_new)
