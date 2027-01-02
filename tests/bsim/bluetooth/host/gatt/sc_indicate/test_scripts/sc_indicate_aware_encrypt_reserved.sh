#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# A client sets only a Reserved bit in the Service Changed CCC. With the
# subscription not enforced, it still gets no Service Changed when it
# encrypts the link.
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_name='sc_indicate'
test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_${test_name}_overlay-no-enforce_conf"
simulation_id="${BOARD_TS}_${test_name}_aware_encrypt_reserved"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server_aware_encrypt_reserved -RealEncryption=1

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=client_aware_encrypt_reserved -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=30e6 "$@"

wait_for_background_jobs
