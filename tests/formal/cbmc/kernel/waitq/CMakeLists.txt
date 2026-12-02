# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_waitq)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  HEADERS kernel/include/priority_q.h
  HARNESS proofs/waitq.c
  PROOFS
    proof_z_priq_simple_add
    proof_z_priq_simple_best
    proof_z_priq_simple_remove
    proof_z_priq_simple_sequence
  UNWIND 6
)
