# SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(eap_tls)

target_sources(app PRIVATE src/main.c)

set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated/)

foreach(credential ca.pem other_ca.pem server.pem server.key peer.pem peer.key)
  generate_inc_file_for_target(app credentials/${credential} ${gen_dir}/${credential}.inc)
endforeach()
