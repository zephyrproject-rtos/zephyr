# SPDX-License-Identifier: Apache-2.0

zephyr_include_directories(.)

if(CONFIG_PM)
  zephyr_library()
  zephyr_library_sources(power.c)
endif()
