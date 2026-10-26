# SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(host_ecc_context)

target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth)
target_sources(app PRIVATE src/main.c)

# ecc.c calls test_psa_generate_key() of src/main.c instead of psa_generate_key(), which holds or
# fails its key generations on request
set_source_files_properties(${ZEPHYR_BASE}/subsys/bluetooth/host/ecc.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/host
  PROPERTIES COMPILE_DEFINITIONS psa_generate_key=test_psa_generate_key)

# smp.c calls test_bt_pub_key_get() of src/main.c instead of bt_pub_key_get(), which delivers the
# key between the read and its use on request
set_source_files_properties(${ZEPHYR_BASE}/subsys/bluetooth/host/smp.c
  DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/host
  PROPERTIES COMPILE_DEFINITIONS bt_pub_key_get=test_bt_pub_key_get)

if(CONFIG_TEST_ATOMIC_OPERATIONS_C)
  # smp.c also calls test_z_impl_atomic_or() of src/main.c instead of z_impl_atomic_or(), which
  # delivers the key just before an atomic OR on request
  set_property(SOURCE ${ZEPHYR_BASE}/subsys/bluetooth/host/smp.c
    DIRECTORY ${ZEPHYR_BASE}/subsys/bluetooth/host
    APPEND PROPERTY COMPILE_DEFINITIONS z_impl_atomic_or=test_z_impl_atomic_or)
endif()
