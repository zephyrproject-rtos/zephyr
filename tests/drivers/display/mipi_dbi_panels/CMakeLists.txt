# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

# MIPI DBI panel nodes shared with the display build_all test
list(APPEND DTS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../common)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mipi_dbi_panels)

target_include_directories(app PRIVATE ../common/include)
target_sources(app PRIVATE
  src/main.c
  src/panel_screen.c
  src/spi_sink_emul.c
  ../common/src/display_api_check.c
)
