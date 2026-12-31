#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# A bonded client is change-unaware after a reboot, with no Service Changed
# entry saved for it. When it encrypts the link, it gets the full range, and
# confirming it makes the client change-aware.
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

test_name='sc_indicate'
test_exe="bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_${test_name}_prj_conf"
simulation_id="${BOARD_TS}_${test_name}_aware_missing"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=server_aware_missing_1 -RealEncryption=1 \
  -flash="${simulation_id}_server.log.bin" -flash_erase

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=client_aware_boot_1 -RealEncryption=1 \
  -flash="${simulation_id}_client.log.bin" -flash_erase

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=30e6 "$@"

wait_for_background_jobs

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id}.2 -d=0 \
  -testid=server_aware_missing -RealEncryption=1 \
  -flash="${simulation_id}_server.log.bin" -flash_rm

Execute "./${test_exe}" \
  -v=${verbosity_level} -s=${simulation_id}.2 -d=1 \
  -testid=client_aware_missing -RealEncryption=1 \
  -flash="${simulation_id}_client.log.bin" -flash_rm

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id}.2 \
  -D=2 -sim_length=30e6 "$@"

wait_for_background_jobs
