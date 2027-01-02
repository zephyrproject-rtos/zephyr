# Copyright (c) 2026 Testo SE & Co. KGaA
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ens210)

target_sources(app PRIVATE
  src/ens210_emul.c
  src/main.c
)

zephyr_include_directories(
  src
  ${ZEPHYR_BASE}/drivers/sensor/ams/ens210
)
