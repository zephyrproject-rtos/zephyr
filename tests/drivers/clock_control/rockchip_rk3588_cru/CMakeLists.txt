# SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(rockchip_rk3588_cru_test)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/clock_control)

target_sources(app PRIVATE
  src/main.c
  ${ZEPHYR_BASE}/drivers/clock_control/clock_control_rk3588_cru.c
)
