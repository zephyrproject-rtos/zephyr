#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# Disable test: bt_disable() is called while extended advertising and scanning,
# after a delay that is swept over a few radio events. The controller must
# deinitialize whatever the state of its prepare pipeline.
simulation_id="${BOARD_TS}_disable_with_adv_scan"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_misc_disable_prj_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=disable_with_adv_scan

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=1 -sim_length=10e6 $@

wait_for_background_jobs
