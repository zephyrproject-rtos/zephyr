# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(devicetree)

dt_prop(gpio_path PATH "/zephyr,user" PROPERTY gpio-path REQUIRED)
dt_nodelabel(expected_path NODELABEL test_gpio_1 REQUIRED)
if(NOT gpio_path STREQUAL expected_path)
  message(FATAL_ERROR "Expected gpio-path to be '${expected_path}', got '${gpio_path}'")
endif()

FILE(GLOB app_sources src/*.c)
target_sources(app PRIVATE ${app_sources})
