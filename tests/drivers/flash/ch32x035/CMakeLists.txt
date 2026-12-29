# SPDX-FileCopyrightText: Copyright (c) 2026 Chen Ren
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ch32x035_flash_api)

target_sources(app PRIVATE src/main.c)
