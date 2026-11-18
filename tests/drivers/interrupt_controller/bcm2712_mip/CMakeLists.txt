# Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(bcm2712_mip)

if(CONFIG_TEST_BCM2712_MIP_ROUTES)
  target_sources(app PRIVATE
    src/routes.c
    "${ZEPHYR_BASE}/soc/brcm/bcm2712/soc_irq.c"
  )
  target_compile_definitions(app PRIVATE
    CONFIG_RP1_IRQ=1
    CONFIG_NUM_IRQS=280
  )
  return()
endif()

target_sources(app PRIVATE
  src/mip.c
)
target_include_directories(app PRIVATE
  "${ZEPHYR_BASE}/drivers/interrupt_controller"
)
