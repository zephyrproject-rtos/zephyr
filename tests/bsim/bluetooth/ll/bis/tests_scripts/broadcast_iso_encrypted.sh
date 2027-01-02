#!/usr/bin/env bash
# Copyright 2020 Nordic Semiconductor ASA
# Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# ISO broadcast test with an encrypted BIG: the BIGInfo of an encrypted BIG
# leaves no room for the Channel Map Update Indication in the extended header
# of the AUX_SYNC_IND, so the channel map update of the test changes the
# channel map of the BIG only.
simulation_id="${BOARD_TS}_broadcast_iso_encrypted"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-sequential_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=0 -testid=receive \
  -argstest encrypted

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-sequential_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=1 -testid=broadcast \
  -argstest encrypted

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=30e6 $@

wait_for_background_jobs
