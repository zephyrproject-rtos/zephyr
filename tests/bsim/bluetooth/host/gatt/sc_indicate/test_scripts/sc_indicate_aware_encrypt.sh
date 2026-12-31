#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# A change-unaware client with no range saved encrypts the link. The server
# sends it the full range on its connection only, without a dispatch to all
# peers, and confirming it makes the client change-aware.
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_name='sc_indicate'
test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_${test_name}_overlay-two_conf"
simulation_id="${BOARD_TS}_${test_name}_aware_encrypt"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server_aware_encrypt -RealEncryption=1

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=client_aware_encrypt -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=30e6 "$@"

wait_for_background_jobs
