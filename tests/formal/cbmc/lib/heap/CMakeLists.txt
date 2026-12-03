# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_lib_heap)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS lib/heap/heap.c lib/heap/heap_validate.c
  HARNESS proofs/heap.c
  PROOFS
    proof_sys_heap_init
    proof_sys_heap_alloc
    proof_sys_heap_free
    proof_sys_heap_aligned_alloc
    proof_sys_heap_realloc
    proof_sys_heap_reuse
    proof_sys_heap_sequence
  UNWIND 12
  # A reallocation copies up to the largest block.
  UNWINDSET copy_bytes.0:58
)
