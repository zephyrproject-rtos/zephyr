# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_pipe)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/pipe.c
  HARNESS proofs/pipe.c
  PROOFS
    proof_k_pipe_init
    proof_k_pipe_write
    proof_k_pipe_read
    proof_k_pipe_reset
    proof_k_pipe_close
    proof_k_pipe_sequence
  UNWIND 4
  # The loops over the passes of a read and of a write: one wait, two passes.
  UNWINDSET z_impl_k_pipe_read.1:2 z_impl_k_pipe_write.1:2
)
