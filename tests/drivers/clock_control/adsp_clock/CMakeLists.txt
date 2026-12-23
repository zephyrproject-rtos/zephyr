# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(adsp_clock_control)

if(CONFIG_SOC_SERIES_INTEL_ADSP_ACE)
  target_sources(app PRIVATE src/pstate.c)
else()
  target_sources(app PRIVATE src/main.c)
endif()
