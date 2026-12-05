# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(benchmark)

set(app_sources src/benchmark.c)

if(CONFIG_SAMPLE_BM_LISTENERS)
  list(APPEND app_sources src/lis.c)

elseif(CONFIG_SAMPLE_BM_SUBSCRIBERS)
  list(APPEND app_sources src/sub.c)

elseif(CONFIG_SAMPLE_BM_MSG_SUBSCRIBERS)
  list(APPEND app_sources src/msg_sub.c)

elseif(CONFIG_SAMPLE_BM_ASYNC_LISTENERS)
  list(APPEND app_sources src/async_lis.c)

endif()

target_sources(app PRIVATE ${app_sources})
