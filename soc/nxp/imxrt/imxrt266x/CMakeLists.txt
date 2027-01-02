#
# SPDX-FileCopyrightText: Copyright 2026 NXP
#
# SPDX-License-Identifier: Apache-2.0
#

# This core's image: its bring-up code and its memory layout.
zephyr_sources_ifdef(CONFIG_SOC_SERIES_IMXRT266X_CM85
  soc.c
  soc_clock.c
  soc_clock_window.S
  trdc_setup.c
)

# Boards may supply a custom fixed MPU table. DT memory attributes may describe
# disjoint regions, but must not duplicate mappings in the custom table.

zephyr_sources_ifdef(CONFIG_PM power.c)

zephyr_include_directories(.)

if(CONFIG_SOC_SERIES_IMXRT266X_CM85)
  set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/linker.ld CACHE INTERNAL "")
endif()
