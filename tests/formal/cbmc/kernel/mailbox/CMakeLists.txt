# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_mailbox)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/mailbox.c
  HARNESS proofs/mailbox.c
  PROOFS
    proof_k_mbox_init
    proof_k_mbox_put
    proof_k_mbox_get
    proof_k_mbox_data_get
  UNWIND 5
)
