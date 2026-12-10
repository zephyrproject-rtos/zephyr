#SPDX - License - Identifier : Apache - 2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(handsfree_ag)

FILE(GLOB app_sources src/*.c)
target_sources(app PRIVATE ${app_sources})
target_sources_ifdef(CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL app PRIVATE src/native/native_cc.c)

zephyr_library_include_directories(${ZEPHYR_BASE}/samples/bluetooth)
