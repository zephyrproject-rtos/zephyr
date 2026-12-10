# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(settings_nvs_name_cache)

# The test sets up a second instance of the backend, and resets the sources of settings
zephyr_include_directories(
  ${ZEPHYR_BASE}/subsys/settings/include
  ${ZEPHYR_BASE}/subsys/settings/src
)

target_sources(app PRIVATE src/main.c)

# The test counts calls to nvs_read() made by the Settings NVS backend
zephyr_ld_options(-Wl,--wrap=nvs_read)
