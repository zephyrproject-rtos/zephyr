# SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices Inc.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(i2s_stream)

target_sources(app PRIVATE src/main.c)
