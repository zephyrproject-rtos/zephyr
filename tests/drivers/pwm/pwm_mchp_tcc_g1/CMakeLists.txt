# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(pwm_mchp_tcc_g1)

target_include_directories(app PRIVATE
  src
  "${ZEPHYR_BASE}/drivers/pwm"
  "${ZEPHYR_HAL_MICROCHIP_MODULE_DIR}/packs/pic32c/pic32cz_ca/pic32cz_ca90/include"
)
target_sources(app PRIVATE src/main.c)
