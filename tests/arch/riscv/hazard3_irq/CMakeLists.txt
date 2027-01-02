# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(hazard3_irq)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/drivers/interrupt_controller
  ${ZEPHYR_HAL_RPI_PICO_MODULE_DIR}/src/rp2350/hardware_regs/include
)
target_sources(app PRIVATE
  src/dispatch.S
  src/main.c
)
