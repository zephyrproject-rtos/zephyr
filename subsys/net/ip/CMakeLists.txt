# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(
  ${ZEPHYR_BASE}/include/zephyr/net/net_if.h
  ${ZEPHYR_BASE}/include/zephyr/net/net_ip.h
)

zephyr_library()
zephyr_library_include_directories(.)
zephyr_library_compile_definitions_ifdef(
  CONFIG_NEWLIB_LIBC __LINUX_ERRNO_EXTENSIONS__
  )

zephyr_library_sources(
  net_core.c
  net_if.c
  net_timeout.c
  utils.c
  )

zephyr_library_sources_ifdef(CONFIG_NET_CONTEXT net_context.c)

if(CONFIG_NET_OFFLOAD)
  zephyr_library_sources(net_pkt.c)
endif()

zephyr_library_sources_ifdef(CONFIG_NET_MGMT_EVENT   net_mgmt.c)

# The ICMP API supports offloading, so build it whenever IP is enabled
# (not only for the native stack), keeping the ping command available on
# offloaded-only devices.
zephyr_library_sources_ifdef(CONFIG_NET_IP icmp.c)

if(CONFIG_NET_NATIVE)
  zephyr_library_sources(net_pkt.c)
  zephyr_library_sources(net_tc.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IP           connection.c)
  zephyr_library_sources_ifdef(CONFIG_NET_6LO          6lo.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4_AUTO    ipv4_autoconf.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4         icmpv4.c ipv4.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4_ACD     ipv4_acd.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4_IGMP    igmp.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4_NAT     ipv4_nat.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV6         icmpv6.c nbr.c
                                                       ipv6.c ipv6_nbr.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV6_MLD     ipv6_mld.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV6_PE      ipv6_pe.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV6_FRAGMENT     ipv6_fragment.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4_FRAGMENT     ipv4_fragment.c)
  zephyr_library_sources_ifdef(CONFIG_NET_MGMT_EVENT   net_mgmt.c)
  zephyr_library_sources_ifdef(CONFIG_NET_GSO          gso.c)
  zephyr_library_sources_ifdef(CONFIG_NET_PMTU         pmtu.c)
  zephyr_library_sources_ifdef(CONFIG_NET_IPV4_ROUTE   route_ipv4.c)
  zephyr_library_sources_ifdef(CONFIG_NET_PMTU_DPLPMTUD dplpmtud.c)
  zephyr_library_sources_ifdef(CONFIG_NET_STATISTICS   net_stats.c)
  zephyr_library_sources_ifdef(CONFIG_NET_TCP          tcp.c)
  zephyr_library_sources_ifdef(CONFIG_NET_UDP          udp.c)
  zephyr_library_sources_ifdef(CONFIG_NET_PROMISCUOUS_MODE promiscuous.c)

  if(CONFIG_NET_IPV4_ROUTE OR CONFIG_NET_IPV6_ROUTE)
    zephyr_library_sources(route.c)
  endif()

  if(CONFIG_NET_IPV6_ROUTE_MCAST OR CONFIG_NET_IPV6_ROUTE)
    zephyr_library_sources(route_ipv6.c)
  endif()

  # Net Connection Socket Adapters
  zephyr_library_sources_ifdef(CONFIG_NET_CONNECTION_SOCKETS  connection.c)
  zephyr_library_sources_ifdef(CONFIG_NET_SOCKETS_PACKET      packet_socket.c)
  zephyr_library_sources_ifdef(CONFIG_NET_SOCKETS_CAN         canbus_socket.c)

  if(CONFIG_NET_TCP_ISN_RFC6528 OR CONFIG_NET_IPV6_PE OR CONFIG_NET_IPV6_IID_STABLE)
    zephyr_library_link_libraries_ifdef(CONFIG_MBEDTLS_BUILTIN mbedtls_iface)
  endif()
endif()

if(CONFIG_NET_PKT_ALLOC_STATS)
  zephyr_linker_sources(DATA_SECTIONS iterables_net_pkt_alloc_stats.ld)
  zephyr_iterable_section(NAME net_pkt_alloc_stats_slab GROUP DATA_REGION
    ${XIP_ALIGN_WITH_INPUT})
endif()

# To get private includes like net_shell.h
zephyr_library_include_directories(. ${ZEPHYR_BASE}/subsys/net/lib)

zephyr_library_include_directories(
  ${ZEPHYR_BASE}/kernel/include
  ${ARCH_DIR}/${ARCH}/include
  )

if(CONFIG_NET_UNITY_BUILD)
  zephyr_library_unity(UNDEF
    BUF_ALLOC_TIMEOUT
    MAX_NAME_LEN
    MAX_REACHABLE_TIME
    NET_BUF_TIMEOUT
    NET_LOG_LEVEL
    PKT_WAIT_TIME
    THREAD_PRIORITY
    dbg_addr
    dbg_addr_recv
  )
endif()
