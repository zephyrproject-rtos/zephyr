# Copyright (c) 2026 Sentek Pty Ltd
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(log_backend_fcb)

#provide path to private header file fcb_priv.h for this library only
zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/fs/fcb)

target_sources(app PRIVATE src/main.c)
