# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dhcpv6)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/ip)
target_sources(app PRIVATE src/main.c)

zephyr_compile_definitions(CONFIG_NET_DHCPV6)
zephyr_compile_definitions(CONFIG_NET_DHCPV6_LOG_LEVEL=LOG_LEVEL_ERR)

if(CONFIG_NET_IPV6_ND)
  zephyr_compile_definitions(CONFIG_NET_DHCPV6_START_ON_RA)
endif()

if(CONFIG_NET_IPV6_DAD)
  zephyr_compile_definitions(CONFIG_NET_DHCPV6_DECLINE_ON_DAD_FAILURE)
endif()
