# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_event)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/events.c
  HARNESS proofs/event.c
  PROOFS
    proof_k_event_init
    proof_k_event_post
    proof_k_event_set
    proof_k_event_set_masked
    proof_k_event_clear
    proof_k_event_wait
    proof_k_event_wait_all
    proof_k_event_wait_safe
    proof_k_event_wait_all_safe
    proof_k_event_sequence
  UNWIND 5
)
