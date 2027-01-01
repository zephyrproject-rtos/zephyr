#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
#
# The database changes again after the client got Database Out Of Sync, and
# the client gets the error again. The server uses a non-default identity.
set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_gatt_caching_second_change_other_id_no_eatt"
test_exe="bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./${test_exe} -v=${verbosity_level} -s=${simulation_id} -d=0 \
    -testid=gatt_client_second_change_no_eatt -RealEncryption=1

Execute ./${test_exe} -v=${verbosity_level} -s=${simulation_id} -d=1 \
    -testid=gatt_server_second_change_other_id_no_eatt -RealEncryption=1

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
    -D=2 -sim_length=60e6 $@

wait_for_background_jobs
