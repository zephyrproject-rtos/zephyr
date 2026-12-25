#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

# Periodic advertising sync terminated while an auxiliary scan event is
# scheduled for the AUX_CHAIN_IND: in every periodic advertising event the
# playback device sends the AUX_CHAIN_IND 3 ms after the AUX_SYNC_IND, too late
# for the periodic sync event to receive it, and the scanner terminates the
# sync at points in time from the AUX_SYNC_IND to the end of the AUX_CHAIN_IND.
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

exe="bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf"

simulation_id="${BOARD_TS}_advx_sync_chain_term_sched"
verbosity_level=2

# The periodic advertising, which the playback device sends, written by
# test_data/gen_sync_chain.py into the results of the simulation
results="${BSIM_OUT_PATH}/results/${simulation_id}"
mkdir -p "${results}"
python3 "${ZEPHYR_BASE}/$(guess_test_relpath)/test_data/gen_sync_chain.py" "${results}" ||
  exit 1
playback="${results}/sync_chain_far"

cd ${BSIM_OUT_PATH}/bin

Execute "./${exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=sync_chain_term_sched

Execute ./bs_device_2G4_playback \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -inputf=${playback} -rxoff -rssioff

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=20e6 $@

wait_for_background_jobs
