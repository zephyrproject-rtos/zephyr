# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(avdtp)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE "${ZEPHYR_BASE}/subsys/bluetooth")
target_link_options(app PUBLIC
  -Wl,--wrap=bt_l2cap_chan_connect
  -Wl,--wrap=bt_l2cap_br_chan_send_cb
  -Wl,--wrap=bt_work_submit
  -Wl,--wrap=bt_work_reschedule
)
