# Copyright (c) 2026 MIPS Holding Inc.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(arc_context_regs)

target_sources(app PRIVATE src/main.c src/regs.S)
