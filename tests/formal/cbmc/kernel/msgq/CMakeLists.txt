# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_msgq)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/msg_q.c
  HARNESS proofs/msgq.c
  PROOFS
    proof_k_msgq_init
    proof_k_msgq_alloc_init
    proof_k_msgq_cleanup
    proof_k_msgq_put
    proof_k_msgq_put_front
    proof_k_msgq_get
    proof_k_msgq_peek
    proof_k_msgq_peek_at
    proof_k_msgq_purge
    proof_k_msgq_get_attrs
    proof_k_msgq_sequence
  UNWIND 10
)
