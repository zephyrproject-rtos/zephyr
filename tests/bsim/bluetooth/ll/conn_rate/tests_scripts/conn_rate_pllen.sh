#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# Shorter Connection Intervals test: with the smallest frame space, the
# central steps the PHY up from 1M to 2M and 4M (when supported) and back down,
# requesting the shortest connection interval sustained on each PHY, and prints
# the connection events and Tx-Rx exchanges per second, idle and with traffic.
# On the fastest PHY, the peripheral requests subrating.
# Software tIFS Trx switching using the Radio PLLEN state.
simulation_id="${BOARD_TS}_conn_rate_pllen"
verbosity_level=2
EXECUTE_TIMEOUT=120

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_conn_rate_prj_conf_overlay-pllen_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=peripheral

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_conn_rate_prj_conf_overlay-pllen_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=central

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=60e6 $@

wait_for_background_jobs
