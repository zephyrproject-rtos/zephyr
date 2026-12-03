# Copyright (c) 2024 Analog Devices, Inc.
# SPDX-License-Identifier: Apache-2.0

# zephyr-keep-sorted-start
add_subdirectory_ifdef(CONFIG_AD2S1210 ad2s1210)
add_subdirectory_ifdef(CONFIG_ADE7978 ade7978)
add_subdirectory_ifdef(CONFIG_ADIS1647X adis1647x)
add_subdirectory_ifdef(CONFIG_ADIS16607 adis16607)
add_subdirectory_ifdef(CONFIG_ADLTC2990 adltc2990)
add_subdirectory_ifdef(CONFIG_ADT7310 adt7310)
add_subdirectory_ifdef(CONFIG_ADT7420 adt7420)
add_subdirectory_ifdef(CONFIG_ADT7604 adt7604)
add_subdirectory_ifdef(CONFIG_ADXL313 adxl313)
add_subdirectory_ifdef(CONFIG_ADXL345 adxl345)
add_subdirectory_ifdef(CONFIG_ADXL355 adxl355)
add_subdirectory_ifdef(CONFIG_ADXL362 adxl362)
add_subdirectory_ifdef(CONFIG_ADXL367 adxl367)
add_subdirectory_ifdef(CONFIG_ADXL372 adxl372)
add_subdirectory_ifdef(CONFIG_LTC4286 ltc4286)
add_subdirectory_ifdef(CONFIG_MAX30009 max30009)
add_subdirectory_ifdef(CONFIG_MAX30210 max30210)
add_subdirectory_ifdef(CONFIG_SENSOR_MAX32664C max32664c)
add_subdirectory_ifdef(CONFIG_SENSOR_MAXM86161 maxm86161)
# zephyr-keep-sorted-stop
