#!/usr/bin/env bash
# Copyright (c) 2026 Alex Pruteanu
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# Dual-role peripheral setup regression test: a DUT maintaining a 7.5 ms central
# link accepts 15 ms peripheral connections across swept transmit-window phases
# without failing with BT_HCI_ERR_CONN_FAIL_TO_ESTAB (0x3e) or dropping its
# central link.
simulation_id="${BOARD_TS}_conn_dual_role_setup_split"
verbosity_level=2

exe="bs_${BOARD_TS}_tests_bsim_bluetooth_ll_conn_prj_split_conf_overlay-dual_role_conf"

cd ${BSIM_OUT_PATH}/bin

Execute ./${exe} \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=dual_role_peer_periph

Execute ./${exe} \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=dual_role_dut

Execute ./${exe} \
  -v=${verbosity_level} -s=${simulation_id} -d=2 -testid=dual_role_host

Execute ./${exe} \
  -v=${verbosity_level} -s=${simulation_id} -d=3 -testid=dual_role_anchor

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=4 -sim_length=30e6 $@

wait_for_background_jobs
