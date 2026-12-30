#!/usr/bin/env bash
# Copyright (c) 2026 Jose M. Requena Plens
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_iso_bis_big_sync_term_sweep_two"
verbosity_level=2
EXECUTE_TIMEOUT=120

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_iso_bis_prj_conf \
    -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=broadcaster

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_iso_bis_prj_conf \
    -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=receiver_big_sync_term_sweep_two

# It starts half a periodic advertising interval (150 ms) later, so that the receiver does not
# have to receive the periodic advertising of both broadcasters at the same time
Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_iso_bis_prj_conf \
    -v=${verbosity_level} -s=${simulation_id} -d=2 -testid=broadcaster_background \
    -start_offset=75e3

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
    -D=3 -sim_length=60e6 $@

wait_for_background_jobs
