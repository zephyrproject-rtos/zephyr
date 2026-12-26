# Copyright (c) 2026 Swarovski Optik AG & Co KG
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(device)

target_sources(app PRIVATE src/main.c)
