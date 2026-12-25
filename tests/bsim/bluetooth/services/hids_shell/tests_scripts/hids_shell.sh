#!/usr/bin/env bash
# Copyright 2026 Xiaomi Corporation
# SPDX-License-Identifier: Apache-2.0

# HID Service shell test: the server registers the HID Service through the
# shell commands and checks `hids info` while a Host is connected but not yet
# encrypted, and after a Report value longer than the fixed report lengths was
# stored. The client only connects and disconnects.

set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_hids_shell"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_services_hids_shell_prj_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 -testid=hids_shell_server -RealEncryption=1

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_services_hids_shell_prj_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=1 -testid=hids_shell_client -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} -D=2 -sim_length=10e6 $@

wait_for_background_jobs
