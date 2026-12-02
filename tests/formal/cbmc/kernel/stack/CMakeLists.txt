# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_stack)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/stack.c
  HARNESS proofs/stack.c
  PROOFS
    proof_k_stack_init
    proof_k_stack_alloc_init
    proof_k_stack_cleanup
    proof_k_stack_push
    proof_k_stack_pop
    proof_k_stack_sequence
  UNWIND 5
)
