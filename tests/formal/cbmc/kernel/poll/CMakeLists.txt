# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cbmc_kernel_poll)

target_sources(app PRIVATE src/main.c)

include(${ZEPHYR_BASE}/tests/formal/cbmc/cbmc.cmake)

zephyr_cbmc_proofs(
  UNITS kernel/poll.c
  HARNESS proofs/poll.c
  PROOFS
    proof_k_poll_event_init
    proof_k_poll_signal
    proof_k_poll_signal_raise
    proof_z_handle_obj_poll_events
    proof_z_handle_obj_poll_events_all
    proof_k_poll
    proof_k_poll_signaled
  UNWIND 6
  UNWINDSET
    register_events.0:3
    clear_event_registrations.0:3
    z_handle_obj_poll_events_all.0:4
)

# The proofs verify the signaling of poll events, which the kernel model provides otherwise.
target_compile_definitions(cbmc_harness PRIVATE CBMC_KERNEL_MODEL_WITHOUT_POLL)
