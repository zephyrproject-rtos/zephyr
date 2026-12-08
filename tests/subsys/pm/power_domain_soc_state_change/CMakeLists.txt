# Copyright 2025 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(power_domain_soc_state_change)

if(CONFIG_TEST_POWER_LOSS)
  target_sources(app PRIVATE src/power_loss.c)
  target_include_directories(app PRIVATE
    ${ZEPHYR_BASE}/kernel/include
    ${ZEPHYR_BASE}/arch/${ARCH}/include
  )
else()
  target_sources(app PRIVATE src/main.c)
endif()
