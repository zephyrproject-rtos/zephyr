# SPDX-FileCopyrightText: Copyright (c) 2026 Siemens AG
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(coap_edhoc)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/lib/coap)
target_link_options(app PUBLIC -Wl,--wrap=edhoc_error_encode)

zephyr_linker_sources(DATA_SECTIONS sections-ram.ld)
