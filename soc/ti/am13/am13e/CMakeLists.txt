# Texas Instruments AM13E MCU Series
#
# Copyright (c) 2026 Texas Instruments Incorporated
#
# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)
zephyr_include_directories(../../mspm_am13)

zephyr_sources(soc.c)
zephyr_sources_ifdef(CONFIG_ARM_MPU mpu_regions.c)
zephyr_sources(../../mspm_am13/soc_peripheral_delay.c)
add_subdirectory(../../mspm_am13 mspm_am13)
