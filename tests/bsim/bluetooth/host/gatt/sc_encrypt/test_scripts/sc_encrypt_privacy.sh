#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# Same as sc_encrypt.sh with privacy. The reconnecting client subscribed with
# its RPA before bonding: the range is still saved under its identity address,
# and only that range is sent to it.

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_sc_encrypt_overlay-privacy_conf"
simulation_id="${BOARD_TS}_sc_encrypt_privacy"
verbosity_level=2
EXECUTE_TIMEOUT=120

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server -RealEncryption=1

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=client_reconnect -RealEncryption=1

Execute "./${test_exe}" -v=${verbosity_level} -s=${simulation_id} -d=2 \
  -testid=client_stay -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=3 -sim_length=30e6 "$@"

wait_for_background_jobs
