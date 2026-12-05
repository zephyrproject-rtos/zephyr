# Copyright (c) 2024 Analog Devices, Inc.
# SPDX-License-Identifier: Apache-2.0

# zephyr-keep-sorted-start
add_subdirectory_ifdef(CONFIG_BQ274XX bq274xx)
add_subdirectory_ifdef(CONFIG_FDC1004 fdc1004)
add_subdirectory_ifdef(CONFIG_FDC2X1X fdc2x1x)
add_subdirectory_ifdef(CONFIG_INA219 ina219)
add_subdirectory_ifdef(CONFIG_INA2XX ina2xx)
add_subdirectory_ifdef(CONFIG_INA3221 ina3221)
add_subdirectory_ifdef(CONFIG_INA7XX ina7xx)
add_subdirectory_ifdef(CONFIG_LM95234 lm95234)
add_subdirectory_ifdef(CONFIG_OPT300X opt300x)
add_subdirectory_ifdef(CONFIG_SENSOR_DRV505X drv505x)
add_subdirectory_ifdef(CONFIG_SENSOR_OPT4048 opt4048)
add_subdirectory_ifdef(CONFIG_TI_HDC ti_hdc)
add_subdirectory_ifdef(CONFIG_TI_HDC20XX ti_hdc20xx)
add_subdirectory_ifdef(CONFIG_TI_HDC302X ti_hdc302x)
add_subdirectory_ifdef(CONFIG_TMAG5170 tmag5170)
add_subdirectory_ifdef(CONFIG_TMAG5273 tmag5273)
add_subdirectory_ifdef(CONFIG_TMP007 tmp007)
add_subdirectory_ifdef(CONFIG_TMP1075 tmp1075)
add_subdirectory_ifdef(CONFIG_TMP108 tmp108)
add_subdirectory_ifdef(CONFIG_TMP112 tmp112)
add_subdirectory_ifdef(CONFIG_TMP114 tmp114)
add_subdirectory_ifdef(CONFIG_TMP11X tmp11x)
add_subdirectory_ifdef(CONFIG_TMP435 tmp435)
add_subdirectory_ifdef(CONFIG_TMP451 tmp451)
# zephyr-keep-sorted-stop
