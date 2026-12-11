# Copyright (c) 2025 Prevas A/S
# SPDX-License-Identifier: Apache-2.0

# zephyr-keep-sorted-start
add_subdirectory_ifdef(CONFIG_2SMPB_02E 2smpb_02e)
add_subdirectory_ifdef(CONFIG_D6F d6f)
add_subdirectory_ifdef(CONFIG_SENSOR_D7S d7s)
# zephyr-keep-sorted-stop
