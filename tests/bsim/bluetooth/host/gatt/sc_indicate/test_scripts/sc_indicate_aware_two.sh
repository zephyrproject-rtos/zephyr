#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# Two clients are connected. Client 1 holds the confirmation of a Service
# Changed indication while the indication of a later change is queued to it.
# Its confirmation must not make it change-aware until it confirms the later
# one as well. Client 2, which is not bonded, confirms each one at once and
# becomes change-aware each time.
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_name='sc_indicate'
test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_${test_name}_overlay-two_conf"
simulation_id="${BOARD_TS}_${test_name}_aware_two"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server_aware_two -RealEncryption=1

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=client_aware_two_hold -RealEncryption=1

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=2 \
  -testid=client_aware_two_fast -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=3 -sim_length=30e6 "$@"

wait_for_background_jobs
