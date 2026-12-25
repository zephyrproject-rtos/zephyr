#!/usr/bin/env bash
# Copyright 2020-2024 Nordic Semiconductor ASA
# Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# ISO broadcast test with two BISes in the interleaved arrangement: a
# broadcaster transmits both BISes and a receiver listens to both, across a
# BIG channel map update and until the broadcaster terminates the BIG.
simulation_id="${BOARD_TS}_broadcast_iso_interleaved_two_bis"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-interleaved_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=0 -testid=receive_two_bis

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-interleaved_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=1 -testid=broadcast_two_bis

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=30e6 $@

wait_for_background_jobs
