# Copyright (c) 2026 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(host_decision)

target_sources(app PRIVATE
  src/hci_fake.c
  src/test_adv.c
  src/test_common.c
  src/test_conn.c
  src/test_scan.c
  src/test_tag.c
)
