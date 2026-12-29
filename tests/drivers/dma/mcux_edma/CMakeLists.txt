# Copyright (c) 2026 Powersoft S.p.A.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcux_edma)

if(CONFIG_TEST_MCUX_EDMA_PRIORITY)
  target_sources(app PRIVATE src/priority.c)
else()
  target_sources(app PRIVATE src/halt_on_error.c)
endif()
