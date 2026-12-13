# SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sdhc_rpi_pico_pio)

set(sdhc_dir "${ZEPHYR_BASE}/drivers/sdhc")

target_sources(app PRIVATE
  src/card_model.c
  src/test_bus.c
  src/test_seq.c
)
target_include_directories(app PRIVATE "${sdhc_dir}")

# With the driver enabled its library holds these files already; a second copy would not link.
if(NOT CONFIG_SDHC_RPI_PICO_PIO)
  target_sources(app PRIVATE
    "${sdhc_dir}/sdhc_rpi_pico_pio_bus.c"
    "${sdhc_dir}/sdhc_rpi_pico_pio_seq.c"
  )
endif()
