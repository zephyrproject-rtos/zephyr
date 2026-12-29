#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# With CONFIG_BT_GATT_ENFORCE_CHANGE_UNAWARE, a notification that waits in ATT for
# the only EATT bearer when the database changes is not sent, and its callback
# does not run.

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_enforce_change_unaware_prj_conf"
simulation_id="${BOARD_TS}_enforce_change_unaware_queued"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=server_queued

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=client_queued

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=20e6 "$@"

wait_for_background_jobs
