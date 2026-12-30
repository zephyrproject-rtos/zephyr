# SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(owned_transport)

set(transport_dir "${ZEPHYR_BASE}/kernel/smp/cpu_owned")
target_include_directories(app PRIVATE "${transport_dir}")
target_sources(app PRIVATE
  src/main.c
  "${transport_dir}/transport.c"
)
