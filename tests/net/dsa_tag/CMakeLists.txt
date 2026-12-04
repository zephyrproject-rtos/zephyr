# SPDX-FileCopyrightText: 2026 Basalte bv
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dsa_tag)

target_sources(app PRIVATE src/main.c)
target_sources_ifdef(CONFIG_DSA_TAG_PROTOCOL_KSZ9477 app PRIVATE src/ksz9477.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/ethernet/dsa)
