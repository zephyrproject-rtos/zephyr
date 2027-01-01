#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

# With duplicate filtering, a chained scan response missed once is reported
# when it is later received complete
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# nRF5340 does not send chained scan responses yet (#131467), and an nRF54L
# scanner asserts in lll_scan_aux.c on chained scan responses
if [ "${BOARD}" != "nrf52_bsim/native" ]; then
  echo "Skipping test for ${BOARD}"
  exit 0
fi

exe="bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf_overlay-chained_conf"

simulation_id="${BOARD_TS}_advx_dup_scan_rsp_chained"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=dup_sr_adv

Execute "./${exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=dup_sr_scan

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=10e6 $@

wait_for_background_jobs
