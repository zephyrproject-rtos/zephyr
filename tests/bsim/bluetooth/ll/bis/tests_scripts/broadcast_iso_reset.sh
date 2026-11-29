#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# ISO broadcast across HCI Reset test: the broadcaster creates a BIG, sends
# SDUs and terminates the BIG repeatedly, resetting the Controller after every
# other cycle; every SDU sent must be reported by Number Of Completed Packets.
simulation_id="${BOARD_TS}_broadcast_iso_reset"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_bis_prj_conf_overlay-sequential_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=0 -testid=broadcast_reset

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=1 -sim_length=60e6 $@

wait_for_background_jobs
