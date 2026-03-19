# SPDX-FileCopyrightText: Copyright (c) 2026 Vincent Jardin <vjardin@free.fr>, Free Mobile
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(touch_1200_baud)

target_sources(app PRIVATE src/main.c)
