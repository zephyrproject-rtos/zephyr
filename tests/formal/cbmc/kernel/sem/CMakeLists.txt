# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_sem)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/sem.c
  HARNESS proofs/sem.c
  PROOFS
    proof_k_sem_init
    proof_k_sem_give
    proof_k_sem_take
    proof_k_sem_reset
    proof_k_sem_count_get
    proof_k_sem_sequence
  UNWIND 5
)
