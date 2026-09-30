# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(tmpfs)

target_sources(app PRIVATE
  src/main.c
  ../common/test_fs_util.c
  ../common/test_fs_dirops.c
  ../common/test_fs_open_flags.c
)
