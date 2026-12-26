# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(rfcomm_security)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth)
set_property(SOURCE ${ZEPHYR_BASE}/subsys/bluetooth/host/conn.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/host
  APPEND PROPERTY COMPILE_DEFINITIONS
  bt_conn_set_security=real_bt_conn_set_security
)
