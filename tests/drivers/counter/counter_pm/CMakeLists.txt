# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(counter_pm)

if(CONFIG_TEST_COUNTER_PM_MCUX_LPIT_POLICY_ONLY)
  target_sources(app PRIVATE src/mcux_lpit_policy.c)
else()
  if(NOT CONFIG_TEST_COUNTER_PM_MCUX_LPIT_SYSTEM OR CONFIG_TEST_COUNTER_PM_RUNTIME)
    target_sources(app PRIVATE src/device.c)
  endif()

  target_sources_ifdef(CONFIG_TEST_COUNTER_PM_MCUX_LPIT app PRIVATE src/mcux_lpit.c)
endif()
