# SPDX-FileCopyrightText: Copyright RAKwireless Technology Limited
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lorawan_native_radio)

target_sources(app PRIVATE src/lbt.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/lorawan/native)
