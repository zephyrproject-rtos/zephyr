#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 Develco A/S
# SPDX-License-Identifier: Apache-2.0

# Extended connection creation to the Controller's connectable extended
# advertising cancelled at varying times, some of the cancellations between the
# AUX_CONNECT_REQ and the AUX_CONNECT_RSP, with the AUX_CONNECT_REQs sent from
# an auxiliary scan event. The initiator has to still receive auxiliary PDU data
# and connect afterwards.
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

exe="${exe:-bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf}"

simulation_id="${BOARD_TS}_advx_connect_cancel_ext_adv${sim_suffix:-}"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=conn_cancel_adv

Execute "./${exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=conn_cancel_init_ext_adv

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=60e6 $@

wait_for_background_jobs
