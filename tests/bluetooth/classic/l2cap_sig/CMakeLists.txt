# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(l2cap_sig)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth)
target_link_options(app PUBLIC
  -Wl,--wrap=bt_hci_cmd_send_sync
  -Wl,--wrap=bt_work_submit
  -Wl,--wrap=bt_work_schedule
  -Wl,--wrap=bt_work_reschedule
)
