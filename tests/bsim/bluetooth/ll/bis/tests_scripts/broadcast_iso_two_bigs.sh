#!/usr/bin/env bash
# Copyright (c) 2026 The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# Two BIGs of two BISes each, with two BISes supported per BIG and more ISO
# streams in the Controller: a broadcaster sends on the four BISes, a receiver
# synchronizes to both BIGs, checks which handles name a BIS and stays up while
# the PDUs of the second BIG arrive, and another receiver synchronizes to the
# second BIG and receives on its BISes.
simulation_id="${BOARD_TS}_broadcast_iso_two_bigs"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-two_bigs_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=receive_two_bigs

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-two_bigs_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=receive_big1

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-two_bigs_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=2 -testid=broadcast_two_bigs

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=3 -sim_length=30e6 $@

wait_for_background_jobs
