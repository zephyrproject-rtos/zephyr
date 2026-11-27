# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bt_rfcomm_rx_completion)

target_sources(app PRIVATE src/main.c)
target_link_options(app PUBLIC -Wl,--wrap=bt_l2cap_create_pdu_timeout)
