# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bluetooth_ots_client)

target_sources(app PRIVATE src/main.c src/metadata.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth/services/ots)

# src/metadata.c provides the bt_gatt_read() that ots_client.c calls
set_source_files_properties(${ZEPHYR_BASE}/subsys/bluetooth/services/ots/ots_client.c
  DIRECTORY ${ZEPHYR_BASE}
  PROPERTIES COMPILE_DEFINITIONS bt_gatt_read=fake_bt_gatt_read)
