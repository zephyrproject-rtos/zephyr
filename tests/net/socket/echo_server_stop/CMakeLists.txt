# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(echo_server_stop)

set(sample_dir ${ZEPHYR_BASE}/samples/net/sockets/echo_server)
set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)

target_include_directories(app PRIVATE ${sample_dir}/src)

target_sources(app PRIVATE
  src/main.c
  ${sample_dir}/src/echo-server.c
  ${sample_dir}/src/tcp.c
  ${sample_dir}/src/udp.c
)

set_source_files_properties(${sample_dir}/src/echo-server.c
  PROPERTIES COMPILE_DEFINITIONS main=echo_server_main)

include(${ZEPHYR_BASE}/samples/net/common/common.cmake)

foreach(inc_file echo-apps-cert.der echo-apps-key.der)
  generate_inc_file_for_target(app ${sample_dir}/src/${inc_file} ${gen_dir}/${inc_file}.inc)
endforeach()

include(../stop_common/stop_wraps.cmake)

target_link_options(app PUBLIC "LINKER:--wrap=quit")
