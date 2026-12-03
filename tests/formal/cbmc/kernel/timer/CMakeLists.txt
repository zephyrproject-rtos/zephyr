# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_timer)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/timer.c
  HARNESS proofs/timer.c
  PROOFS
    proof_k_timer_init
    proof_k_timer_start
    proof_k_timer_stop
    proof_k_timer_status_get
    proof_k_timer_status_sync
    proof_k_timer_expiry
    proof_k_timer_cleanup
  UNWIND 5
)
