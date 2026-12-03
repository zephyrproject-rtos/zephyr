# Copyright (c) 2026 ABOV Semiconductor Co.,Ltd.
#
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(${ZEPHYR_CURRENT_MODULE_DIR}/audk32/Framework/CMSIS/Device/ABOV/Include)

zephyr_library_sources(
${ZEPHYR_CURRENT_MODULE_DIR}/audk32/Framework/CMSIS/Device/ABOV/Source/system_a31xxxx.c
)

add_subdirectory_ifdef(CONFIG_SOC_SERIES_A31C15X a31c15x)
