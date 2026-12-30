#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# The Service Changed indication for a database change cannot be sent to a
# bonded client, because all ATT requests are busy. The server must indicate
# the range when the client reconnects.
#
# Same, with a client that uses a resolvable private address before it bonds,
# and without Bluetooth settings.
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_name='sc_indicate'
test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_${test_name}"
test_exe="${test_exe}_overlay-privacy-no-settings_conf"
simulation_id="${BOARD_TS}_${test_name}_keep_no_request_privacy"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server_keep_no_request -RealEncryption=1

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=client_keep_no_request -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=30e6 "$@"

wait_for_background_jobs
