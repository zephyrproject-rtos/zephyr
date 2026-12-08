# Copyright (c) 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bluetooth_ras_codec)

target_sources(app PRIVATE
  src/main.c
  src/step_pair.c
  ${ZEPHYR_BASE}/subsys/bluetooth/services/ras/ras_codec.c
  ${ZEPHYR_BASE}/subsys/bluetooth/services/ras/ras_step_pair.c
)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth/services/ras)
