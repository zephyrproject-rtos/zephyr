# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(dhcpv6_server)

target_include_directories(app PRIVATE
  ${ZEPHYR_BASE}/subsys/net/ip
  ${ZEPHYR_BASE}/subsys/net/lib/dhcpv6)
target_sources(app PRIVATE src/main.c)

# This is a white-box test: src/main.c includes dhcpv6_server.c directly in
# order to reach the internal binding and pool handling. The Kconfig options
# the implementation uses are therefore injected here instead of via prj.conf,
# as enabling CONFIG_NET_DHCPV6_SERVER would compile the implementation into
# the networking library as well and the two copies would collide at link
# time. The same is done in tests/net/dhcpv6 for the DHCPv6 client.
zephyr_compile_definitions(CONFIG_NET_DHCPV6_SERVER)
zephyr_compile_definitions(CONFIG_NET_DHCPV6_SERVER_LOG_LEVEL=LOG_LEVEL_ERR)
zephyr_compile_definitions(CONFIG_NET_DHCPV6_SERVER_LEASES_OBJPOOL_COUNT=4)
zephyr_compile_definitions(CONFIG_NET_DHCPV6_SERVER_VALID_LIFETIME=86400)
zephyr_compile_definitions(CONFIG_NET_DHCPV6_SERVER_PREFERRED_LIFETIME=43200)
