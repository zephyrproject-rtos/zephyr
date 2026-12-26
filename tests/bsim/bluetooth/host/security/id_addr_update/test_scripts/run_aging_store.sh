#!/usr/bin/env bash
# Copyright 2023 Nordic Semiconductor ASA
# Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0
#
# The central bonds with two peripherals that use RPAs. It stores the aging
# counter of a key entry while pairing, before the peer has distributed its
# identity address. After pairing, no keys record may be left under an RPA.

set -eu
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

verbosity_level=2
simulation_id="${BOARD_TS}_id_addr_update_aging_store"

test_path="$(guess_test_long_name)"
central_exe="bs_${BOARD_TS}_${test_path}_central_prj_conf"
peripheral_exe="bs_${BOARD_TS}_${test_path}_peripheral_prj_conf"

cd ${BSIM_OUT_PATH}/bin

Execute "./${central_exe}" \
    -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=central_aging_store

Execute "./${peripheral_exe}" \
    -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=peripheral_aging_store

Execute "./${peripheral_exe}" \
    -v=${verbosity_level} -s=${simulation_id} -d=2 -testid=peripheral_aging_store

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
    -D=3 -sim_length=10e6 $@

wait_for_background_jobs
