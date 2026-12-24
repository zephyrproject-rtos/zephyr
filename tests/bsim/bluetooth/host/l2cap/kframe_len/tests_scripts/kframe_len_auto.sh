#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# The central sends a 1000-octet SDU after the controller has automatically
# updated the LL data length to 251 octets. The Host does not expose the data
# length to the application, so the K-frame size checks that the negotiated
# length is used.
simulation_id="${BOARD_TS}_l2cap_kframe_len_auto"
verbosity_level=2

bsim_exe=./bs_${BOARD_TS}_tests_bsim_bluetooth_host_l2cap_kframe_len_prj_conf_overlay-auto-dle_conf

cd ${BSIM_OUT_PATH}/bin

Execute "${bsim_exe}" -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=peripheral
Execute "${bsim_exe}" -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=central

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} -D=2 -sim_length=20e6 $@

wait_for_background_jobs
