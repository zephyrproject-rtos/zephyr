# Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(pulse_io_api)

target_sources(app PRIVATE src/main.c)
target_sources_ifdef(CONFIG_PULSE_IO_NRF_PWM app PRIVATE src/nrf_pwm.c)
target_sources_ifdef(CONFIG_PULSE_IO_RPI_PICO_PIO app PRIVATE src/rpi_pico_pio.c)
