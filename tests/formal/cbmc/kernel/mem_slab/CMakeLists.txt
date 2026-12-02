# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_mem_slab)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/mem_slab.c
  HARNESS proofs/mem_slab.c
  PROOFS
    proof_k_mem_slab_init
    proof_k_mem_slab_alloc
    proof_k_mem_slab_free
    proof_k_mem_slab_runtime_stats_get
    proof_k_mem_slab_sequence
  UNWIND 7
)
