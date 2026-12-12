# Copyright (c) 2026 A-Eberle <Daniel.Kampert@a-eberle.de>
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ads7028)

target_sources(app PRIVATE src/main.c)
