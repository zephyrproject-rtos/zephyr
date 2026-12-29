#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

if [ "${BOARD}" != "nrf52_bsim/native" ]; then
  echo "Skipping test for ${BOARD}"
  exit 0
fi

# A Controller without the Peripheral role refuses high duty cycle directed
# advertising, and still accepts low duty cycle directed advertising.
simulation_id="${BOARD_TS}_adv_hdcd_unsupported"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_broadcaster_prj_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=adv_hdcd_unsupported

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=1 -sim_length=1e6 $@

wait_for_background_jobs
