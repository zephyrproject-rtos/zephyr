# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mgmt)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/net/ip)
target_sources(app PRIVATE src/mgmt.c)
target_sources_ifdef(CONFIG_TEST_NET_MGMT_OWNED_INFO app PRIVATE src/owned_info.c)

if(CONFIG_NET_TC_THREAD_PREEMPTIVE AND CONFIG_NET_MGMT_EVENT_THREAD AND NOT CONFIG_SMP
   AND LINKER MATCHES "^(ld|lld)$")
  target_compile_definitions(app PRIVATE TEST_NET_MGMT_QUEUE_PROGRESS)
  target_link_options(app PUBLIC "LINKER:--wrap=z_impl_k_msgq_get")
endif()
