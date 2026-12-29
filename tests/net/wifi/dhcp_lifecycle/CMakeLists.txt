# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wifi_dhcp_lifecycle)

target_sources(app PRIVATE src/main.c)
target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/drivers/wifi/hwsim
  ${ZEPHYR_BASE}/drivers/wifi/nrf_wifi/inc
)
target_link_libraries(app PRIVATE hostap)

# Observe DHCP on the medium, and inject faults into the driver ops.
zephyr_ld_options(
  -Wl,--wrap=hwsim_medium_xmit
  -Wl,--wrap=hwsim_wpa_supp_ops
)
