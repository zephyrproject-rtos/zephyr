# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(coap_client_test)

set(APP_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src)

# Add test sources
target_sources(app PRIVATE ${APP_SRC_DIR}/main.c)
target_sources(app PRIVATE ${APP_SRC_DIR}/stubs.c)
target_sources(app PRIVATE ${APP_SRC_DIR}/tcp.c)
target_sources(app PRIVATE ${ZEPHYR_BASE}/subsys/net/lib/coap/coap_client_tcp.c)
target_sources(app PRIVATE ${ZEPHYR_BASE}/subsys/net/lib/coap/coap_client.c)
target_sources(app PRIVATE ${ZEPHYR_BASE}/subsys/net/lib/coap/coap.c)

# Add includes directories
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/include/)

target_compile_definitions(app PRIVATE _POSIX_C_SOURCE=200809L)

add_compile_definitions(CONFIG_ZVFS_POLL_MAX=3)
# coap_client.c copies AF_INET destination addresses with net_sockaddr_copy(),
# which rejects families that the build does not support. The test compiles the
# library without the Kconfig network stack, so declare the family it uses.
add_compile_definitions(CONFIG_NET_IPV4=1)
add_compile_definitions(CONFIG_NET_IF_UNICAST_IPV4_ADDR_COUNT=1)
add_compile_definitions(CONFIG_NET_IF_MCAST_IPV4_ADDR_COUNT=1)
add_compile_definitions(CONFIG_COAP_CLIENT=1)
add_compile_definitions(CONFIG_COAP_CLIENT_TCP=1)
add_compile_definitions(CONFIG_COAP_OVER_RELIABLE_TRANSPORT=1)
add_compile_definitions(CONFIG_COAP_CLIENT_TCP_REQUEST_TIMEOUT=30000)
add_compile_definitions(CONFIG_COAP_CLIENT_TCP_EXCHANGE_LIFETIME=247000)
if(NOT COAP_CLIENT_NO_MULTICAST)
  add_compile_definitions(CONFIG_COAP_CLIENT_MULTICAST=1)
endif()
add_compile_definitions(CONFIG_COAP_CLIENT_BLOCK_SIZE=256)
if(NOT DEFINED COAP_CLIENT_MESSAGE_SIZE)
  set(COAP_CLIENT_MESSAGE_SIZE 256)
endif()
add_compile_definitions(CONFIG_COAP_CLIENT_MESSAGE_SIZE=${COAP_CLIENT_MESSAGE_SIZE})
add_compile_definitions(CONFIG_COAP_CLIENT_MESSAGE_HEADER_SIZE=48)
add_compile_definitions(CONFIG_COAP_CLIENT_MAX_PATH_LENGTH=32)
# Three: the observe tests register with Observe, Uri-Query and an ETag
add_compile_definitions(CONFIG_COAP_CLIENT_MAX_EXTRA_OPTIONS=3)
add_compile_definitions(CONFIG_COAP_CLIENT_STACK_SIZE=1024)
add_compile_definitions(CONFIG_COAP_CLIENT_THREAD_PRIORITY=10)
add_compile_definitions(CONFIG_COAP_LOG_LEVEL=4)
add_compile_definitions(CONFIG_COAP_INIT_ACK_TIMEOUT_MS=1000)
add_compile_definitions(CONFIG_COAP_CLIENT_MAX_REQUESTS=2)
add_compile_definitions(CONFIG_COAP_CLIENT_MAX_INSTANCES=2)
add_compile_definitions(CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE=4)
add_compile_definitions(CONFIG_COAP_CLIENT_DEDUP_LIFETIME=247)
add_compile_definitions(CONFIG_COAP_MAX_RETRANSMIT=4)
add_compile_definitions(CONFIG_COAP_BACKOFF_PERCENT=200)
add_compile_definitions(CONFIG_COAP_LOG_LEVEL=4)
