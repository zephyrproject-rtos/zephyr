#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# The same as enforce_change_unaware_batched.sh, with the server on an identity
# other than the default one.

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_enforce_change_unaware_prj_conf"
simulation_id="${BOARD_TS}_enforce_change_unaware_batched_other_id"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server_batched_other_id

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=client_batched

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=20e6 "$@"

wait_for_background_jobs
