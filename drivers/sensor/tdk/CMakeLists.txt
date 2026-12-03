# Copyright (c) 2024 Analog Devices, Inc.
# Copyright (c) 2024 TDK InvenSense,
# SPDX-License-Identifier: Apache-2.0

# zephyr-keep-sorted-start
add_subdirectory_ifdef(CONFIG_ICM20689 icm20689)
add_subdirectory_ifdef(CONFIG_ICM20948 icm20948)
add_subdirectory_ifdef(CONFIG_ICM40627 icm40627)
add_subdirectory_ifdef(CONFIG_ICM42605 icm42605)
add_subdirectory_ifdef(CONFIG_ICM4268X icm4268x)
add_subdirectory_ifdef(CONFIG_ICM42X70 icm42x70)
add_subdirectory_ifdef(CONFIG_ICM45686 icm45686)
add_subdirectory_ifdef(CONFIG_ICM566XX icm566xx)
add_subdirectory_ifdef(CONFIG_ICP101XX icp101xx)
add_subdirectory_ifdef(CONFIG_ICP201XX icp201xx)
add_subdirectory_ifdef(CONFIG_ICTX53XX ictx53xx)
add_subdirectory_ifdef(CONFIG_MPU6050 mpu6050)
add_subdirectory_ifdef(CONFIG_MPU9250 mpu9250)
add_subdirectory_ifdef(CONFIG_SENSOR_ITG3200 itg3200)
add_subdirectory_ifdef(CONFIG_TAD2144 tad2144)
# zephyr-keep-sorted-stop
