# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(
  ${ZEPHYR_BASE}/include/zephyr/net/ethernet.h
)

zephyr_include_directories(${ZEPHYR_BASE}/subsys/net/l2)

zephyr_library()
zephyr_library_include_directories(. ${ZEPHYR_BASE}/subsys/net/ip)
zephyr_library_compile_definitions_ifdef(
  CONFIG_NEWLIB_LIBC __LINUX_ERRNO_EXTENSIONS__
)

zephyr_library_sources_ifdef(CONFIG_NET_L2_ETHERNET      ethernet.c)
zephyr_library_sources_ifdef(CONFIG_NET_L2_ETHERNET_MGMT ethernet_mgmt.c)

if(CONFIG_NET_L2_ETHERNET)
  # Import how many L2 multicast addresses each subsystem needs
  import_kconfig(CONFIG_NET_L2_ETHERNET_MCAST_FILTER_ADD_COUNT_ ${DOTCONFIG} add_count_keys)

  # Calculate the sum of all "ADD_COUNT" requirements
  set(add_count_sum 0)
  foreach(add_count ${add_count_keys})
    math(EXPR add_count_sum "${add_count_sum} + ${${add_count}}")
  endforeach()

  if(CONFIG_NET_L2_ETHERNET_MCAST_FILTER_COUNT LESS "${add_count_sum}")
    set(mcast_filter_count ${add_count_sum})
  else()
    set(mcast_filter_count ${CONFIG_NET_L2_ETHERNET_MCAST_FILTER_COUNT})
  endif()

  # The count tells the public header whether the addresses are tracked at
  # all, so every library and the application must see the same value.
  zephyr_compile_definitions(NET_ETH_MCAST_FILTER_COUNT=${mcast_filter_count})

  # Import how many network interfaces each subsystem adds to the ones that
  # have their L2 multicast addresses tracked
  import_kconfig(CONFIG_NET_L2_ETHERNET_MCAST_FILTER_ADD_IFACES_ ${DOTCONFIG} add_ifaces_keys)

  # Calculate the sum of all "ADD_IFACES" requirements, on top of the Ethernet
  # interfaces
  set(mcast_filter_ifaces ${CONFIG_NET_L2_ETHERNET_MCAST_FILTER_IFACE_COUNT})
  foreach(add_ifaces ${add_ifaces_keys})
    math(EXPR mcast_filter_ifaces "${mcast_filter_ifaces} + ${${add_ifaces}}")
  endforeach()

  # Every interface that has IPv4 or IPv6 joins groups, whether the
  # devicetree shows it or not, and the IP level already bounds those
  foreach(ip_ifaces CONFIG_NET_IF_MAX_IPV4_COUNT CONFIG_NET_IF_MAX_IPV6_COUNT)
    if(DEFINED ${ip_ifaces} AND ${ip_ifaces} GREATER mcast_filter_ifaces)
      set(mcast_filter_ifaces ${${ip_ifaces}})
    endif()
  endforeach()

  zephyr_library_compile_definitions(NET_ETH_MCAST_FILTER_IFACES=${mcast_filter_ifaces})
endif()

if(CONFIG_NET_NATIVE)
  zephyr_library_sources_ifdef(CONFIG_NET_ARP              arp.c)
  zephyr_library_sources_ifdef(CONFIG_NET_VLAN             vlan.c)
  zephyr_library_sources_ifdef(CONFIG_NET_STATISTICS_ETHERNET ethernet_stats.c)
  zephyr_library_sources_ifdef(CONFIG_NET_ETHERNET_8021X  ethernet_8021x.c)

  if(CONFIG_NET_GPTP)
    add_subdirectory(gptp)
  endif()

  if(CONFIG_NET_LLDP)
    add_subdirectory(lldp)
  endif()

  if(CONFIG_NET_DSA)
    add_subdirectory(dsa)
  endif()

  if(CONFIG_NET_ETHERNET_BRIDGE)
    add_subdirectory(bridge)
  endif()

endif()
