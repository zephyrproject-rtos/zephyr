# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

if(BOARD MATCHES "qemu_.*")
  set(EXTRA_DTC_OVERLAY_FILE boards/regulator_dummy.overlay)
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(regulator_shell)

target_sources(app PRIVATE src/main.c)
