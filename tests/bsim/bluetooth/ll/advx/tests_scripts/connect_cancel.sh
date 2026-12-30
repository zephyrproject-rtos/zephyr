#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 Develco A/S
# SPDX-License-Identifier: Apache-2.0

# Extended connection creation cancelled at varying times, some of the
# cancellations between the AUX_CONNECT_REQ and the AUX_CONNECT_RSP, with the
# AUX_CONNECT_REQs sent from the primary scan event: the playback device sends
# the AUX_ADV_IND so close to the ADV_EXT_INDs that the scanner receives it in
# the same radio event. The initiator has to still receive auxiliary PDU data.
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

exe="${exe:-bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf}"

simulation_id="${BOARD_TS}_advx_connect_cancel${sim_suffix:-}"
verbosity_level=2

# The advertising, which the playback device sends, written by
# test_data/gen_connect_cancel.py into the results of the simulation
results="${BSIM_OUT_PATH}/results/${simulation_id}"
mkdir -p "${results}"
python3 "${ZEPHYR_BASE}/$(guess_test_relpath)/test_data/gen_connect_cancel.py" "${results}" ||
  exit 1
playback="${results}/connect_cancel"

cd ${BSIM_OUT_PATH}/bin

Execute "./${exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=conn_cancel_init

Execute ./bs_device_2G4_playback \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -inputf=${playback} -rxoff -rssioff

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=20e6 $@

wait_for_background_jobs
