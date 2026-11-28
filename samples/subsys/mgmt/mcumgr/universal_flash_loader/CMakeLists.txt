# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(universal_flash_loader)

target_sources(app PRIVATE src/main.c)
target_sources_ifdef(CONFIG_UNIVERSAL_FLASH_LOADER_SERIAL_SPEED app PRIVATE
  src/settings_serial_speed.c
)
add_subdirectory(mcumgr/grp/flash_img_mgmt)
