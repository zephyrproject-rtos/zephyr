# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(l2cap_sig)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth)
set_property(SOURCE ${ZEPHYR_BASE}/subsys/bluetooth/host/hci_core.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/host
  APPEND PROPERTY COMPILE_DEFINITIONS
  bt_hci_cmd_send_sync=real_bt_hci_cmd_send_sync
  bt_work_submit=real_bt_work_submit
  bt_work_schedule=real_bt_work_schedule
  bt_work_reschedule=real_bt_work_reschedule
)
