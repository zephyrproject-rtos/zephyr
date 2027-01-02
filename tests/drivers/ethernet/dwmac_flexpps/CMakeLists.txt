# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dwmac_flexpps)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/drivers/ethernet/dwc_mac)
target_sources(app PRIVATE src/main.c)
# The included driver normally gets its log level from ETH_DRIVER.
target_compile_definitions(app PRIVATE CONFIG_ETHERNET_LOG_LEVEL=CONFIG_LOG_DEFAULT_LEVEL)
if(TEST_REARM)
  target_compile_definitions(app PRIVATE
    CONFIG_ETH_DWMAC_FLEXPPS_REARM=1
    CONFIG_ETH_DWMAC_FLEXPPS_REARM_STACK_SIZE=1024
    CONFIG_ETH_DWMAC_FLEXPPS_REARM_PRIORITY=0
  )
endif()
