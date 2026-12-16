# SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.24)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ads7142_test)

target_sources(app PRIVATE
  src/test_manual.c
  src/test_autonomous.c
)
