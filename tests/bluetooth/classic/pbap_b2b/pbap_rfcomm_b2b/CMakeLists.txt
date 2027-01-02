# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
include("${CMAKE_CURRENT_LIST_DIR}/../board_config.cmake")

find_package(Zephyr REQUIRED HINTS "$ENV{ZEPHYR_BASE}")
project(bluetooth_classic_pbap_rfcomm_b2b)

target_sources(app PRIVATE
  "../src/test_pbap_b2b.c"
)
