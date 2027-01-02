#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# Validate that scan response data set in fragments that leave no room for the
# Aux Ptr field in the last PDU is received complete by an active scanner, with
# the ADI field in scan response PDUs
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_adv_chain_scan_rsp_frag_adi"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_adv_chain_prj_scan_rsp_adi_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=adv_scan_rsp_frag

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_adv_chain_prj_scan_rsp_adi_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=scan_scan_rsp_frag

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=11e6 $@

wait_for_background_jobs
