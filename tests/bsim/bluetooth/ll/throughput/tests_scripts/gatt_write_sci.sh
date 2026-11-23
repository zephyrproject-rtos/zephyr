#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# GATT Write without Response throughput test, with Shorter Connection Intervals
# using the smallest frame space and the minimum supported connection interval,
# exercised before the Connection Update iterations.
simulation_id="${BOARD_TS}_ll-throughput_sci"
verbosity_level=2
EXECUTE_TIMEOUT=300

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_throughput_prj_conf_overlay-sci_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=0 \
  -testid=central

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_throughput_prj_conf_overlay-sci_conf \
  -v=${verbosity_level} -s=${simulation_id} -RealEncryption=1 -d=1 \
  -testid=peripheral

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=120e6 $@ -argschannel -at=40

wait_for_background_jobs
