# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_condvar)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/condvar.c
  HARNESS proofs/condvar.c
  PROOFS
    proof_k_condvar_init
    proof_k_condvar_signal
    proof_k_condvar_broadcast
    proof_k_condvar_wait
  UNWIND 5
)
