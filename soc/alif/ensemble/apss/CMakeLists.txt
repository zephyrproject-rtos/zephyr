# SPDX-FileCopyrightText: Copyright Alif Semiconductor
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)
zephyr_sources(mmu_regions.c)
zephyr_sources_ifndef(CONFIG_ARMV7_A_NS soc.c)
