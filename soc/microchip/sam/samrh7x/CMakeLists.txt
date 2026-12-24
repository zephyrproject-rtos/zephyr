# SPDX-FileCopyrightText: Copyright (c) 2026 CisLunar Industries
# SPDX-License-Identifier: Apache-2.0

zephyr_sources(soc.c)
zephyr_include_directories(.)

# For pinctrl_soc.h
zephyr_include_directories(../common)

set(SOC_LINKER_SCRIPT ${ZEPHYR_BASE}/include/zephyr/arch/arm/cortex_m/scripts/linker.ld CACHE INTERNAL "")
