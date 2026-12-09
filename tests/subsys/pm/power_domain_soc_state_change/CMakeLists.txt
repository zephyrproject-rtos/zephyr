# Copyright 2025-2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(power_domain_soc_state_change)

if(CONFIG_PM_DEVICE_RUNTIME AND NOT CONFIG_PM_DEVICE_SYSTEM_MANAGED)
  target_sources(app PRIVATE src/runtime.c)
else()
  target_sources(app PRIVATE src/main.c)
endif()
