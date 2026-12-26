# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(snmp)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/lib/snmp)
# For loopback_enable_address_swap()
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/ip)
file(GLOB app_sources src/*.c)
target_sources(app PRIVATE ${app_sources})
