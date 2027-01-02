# Copyright (c) 2026 Innoseis Sensor Technologies B.V.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ntc_thermistor)

file(GLOB app_sources src/*.c)
target_sources(app PRIVATE ${app_sources})

# Test the NTC conversion math directly, without the ADC/sensor device layer
target_sources(app PRIVATE ${ZEPHYR_BASE}/drivers/sensor/ntc_thermistor/ntc_thermistor_calc.c)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/sensor/ntc_thermistor)
