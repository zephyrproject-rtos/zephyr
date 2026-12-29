#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# With CONFIG_BT_GATT_ENFORCE_CHANGE_UNAWARE, a change-unaware client gets the
# Service Changed indication, but no other notification or indication until it
# is change-aware again.

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_enforce_change_unaware_prj_conf"
simulation_id="${BOARD_TS}_enforce_change_unaware"
verbosity_level=2
EXECUTE_TIMEOUT=120

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=server

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=client

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=20e6 "$@"

wait_for_background_jobs
