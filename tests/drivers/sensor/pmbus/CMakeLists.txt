# SPDX-FileCopyrightText: Copyright (c) 2026 Linumiz
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(pmbus_sensor)

target_sources(app PRIVATE
  src/main.c
  ${ZEPHYR_BASE}/tests/drivers/pmbus/common/fake_pmbus_dev.c
)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/tests/drivers/pmbus/common)
