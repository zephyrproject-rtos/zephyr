# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ice)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/lib/ice)

target_sources(app PRIVATE
  src/main.c
)
