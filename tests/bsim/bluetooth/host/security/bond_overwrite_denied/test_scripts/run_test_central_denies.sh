#!/usr/bin/env bash
# Copyright 2022 Nordic Semiconductor ASA
# Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_security_bond_overwrite_denied_central"
verbosity_level=2
exe="./bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf"

cd ${BSIM_OUT_PATH}/bin

Execute "$exe" \
    -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=central_denies -RealEncryption=1

Execute "$exe" \
    -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=central_denies_peer -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} -D=2 -sim_length=20e6 $@

wait_for_background_jobs
