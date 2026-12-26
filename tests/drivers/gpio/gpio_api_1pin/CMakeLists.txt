# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gpio_api_1pin)

target_sources(app PRIVATE
  src/test_config.c
  src/test_pin.c
  src/test_pin_interrupt.c
  src/test_port.c
)
