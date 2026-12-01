#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_mtu_notify"
dev_exe=bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf

cd "${BSIM_OUT_PATH}/bin"

Execute ./${dev_exe} -v=2 -s=${simulation_id} -d=0 -testid=mtu_notify_central

Execute ./${dev_exe} -v=2 -s=${simulation_id} -d=1 -testid=mtu_notify_peripheral

Execute ./bs_2G4_phy_v1 -v=2 -s=${simulation_id} -D=2 -sim_length=10e6 $@

wait_for_background_jobs
