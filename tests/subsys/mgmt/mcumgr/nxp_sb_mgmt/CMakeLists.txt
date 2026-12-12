#
# Copyright (c) 2026 NXP
#
# SPDX-License-Identifier: Apache-2.0
#

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(nxp_sb_mgmt)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/dfu/nxp_sb)
target_sources(app PRIVATE src/main.c src/test_boot.c)
