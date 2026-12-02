# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_queue)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/queue.c
  HARNESS proofs/queue.c
  PROOFS
    proof_k_queue_init
    proof_k_queue_append
    proof_k_queue_prepend
    proof_k_queue_insert
    proof_k_queue_alloc_append
    proof_k_queue_alloc_prepend
    proof_k_queue_append_list
    proof_k_queue_merge_slist
    proof_k_queue_append_list_invalid
    proof_k_queue_get
    proof_k_queue_remove
    proof_k_queue_unique_append
    proof_k_queue_unique_append_held
    proof_k_queue_peek
    proof_k_queue_cancel_wait
    proof_k_queue_sequence
  UNWIND 7
)
