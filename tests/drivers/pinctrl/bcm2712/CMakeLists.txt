# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bcm2712_pinctrl_test)

zephyr_include_directories("${ZEPHYR_BASE}/soc/brcm/bcm2712")
target_include_directories(app PRIVATE "${ZEPHYR_BASE}/drivers/pinctrl")
target_sources(app PRIVATE src/main.c "${ZEPHYR_BASE}/soc/brcm/bcm2712/pinctrl_soc.c")
target_compile_definitions(app PRIVATE CONFIG_PINCTRL_BCM2712=1 CONFIG_PINCTRL_RP1=1)
