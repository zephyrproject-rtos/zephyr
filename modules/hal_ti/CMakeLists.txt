# Copyright (c) 2026 Texas Instruments Incorporated
#
# SPDX-License-Identifier: Apache-2.0

# Families not yet moved to the Zephyr tree are built from their CMake files in hal_ti
add_subdirectory("${ZEPHYR_CURRENT_MODULE_DIR}/simplelink" "${CMAKE_CURRENT_BINARY_DIR}/simplelink")
add_subdirectory(
  "${ZEPHYR_CURRENT_MODULE_DIR}/simplelink_lpf2"
  "${CMAKE_CURRENT_BINARY_DIR}/simplelink_lpf2"
)
add_subdirectory_ifdef(CONFIG_HAS_CC23X0_SDK simplelink_lpf3)
add_subdirectory("${ZEPHYR_CURRENT_MODULE_DIR}/mspm0" "${CMAKE_CURRENT_BINARY_DIR}/mspm0")
add_subdirectory("${ZEPHYR_CURRENT_MODULE_DIR}/tivaware" "${CMAKE_CURRENT_BINARY_DIR}/tivaware")
