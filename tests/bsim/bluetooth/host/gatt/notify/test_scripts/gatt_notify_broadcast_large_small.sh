#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_gatt_notify_broadcast_large_small"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_notify_prj_conf \
    -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=gatt_client_broadcast_large \
    -RealEncryption=1

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_notify_prj_conf \
    -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=gatt_client_broadcast_small \
    -RealEncryption=1

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_gatt_notify_prj_conf \
    -v=${verbosity_level} -s=${simulation_id} -d=2 -testid=gatt_server_broadcast_mtu \
    -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
    -D=3 -sim_length=20e6 $@

wait_for_background_jobs
