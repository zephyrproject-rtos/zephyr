# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(msc_bot)

target_include_directories(app PRIVATE include)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/usb/host)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/usb/uhc)

target_sources(app PRIVATE
  src/main.c
  src/bot_harness.c
  src/bot_fault.c
  src/adapter_validity.c
  src/lun_routing.c
  src/uhc_vrt_test_hooks.c
  src/usbh_xfer_test_evt.c
)
