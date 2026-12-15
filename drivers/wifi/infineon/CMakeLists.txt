# Copyright (c) 2023 Cypress Semiconductor Corporation (an Infineon company) or
# an affiliate of Cypress Semiconductor Corporation
# SPDX-License-Identifier: Apache-2.0

add_subdirectory_ifdef(CONFIG_WIFI_AIROC_WHD whd)
add_subdirectory_ifdef(CONFIG_WIFI_AIROC_NATIVE native)
