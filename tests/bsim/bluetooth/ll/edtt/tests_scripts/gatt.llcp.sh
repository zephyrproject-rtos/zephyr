#!/usr/bin/env bash
# Copyright 2019 Oticon A/S
# SPDX-License-Identifier: Apache-2.0

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

# GATT regression tests based on the EDTTool
SIMULATION_ID="${BOARD_TS}_edtt_gatt_llcp"
VERBOSITY_LEVEL=2
EXECUTE_TIMEOUT=300

CWD="$(cd "$(dirname "${BASH_SOURCE[0]}")" ; pwd -P)"

: "${EDTT_PATH:?EDTT_PATH must be defined}"

cd ${EDTT_PATH}

edtt_transport=()
edtt_device=()
if [[ "${EDTT_EVENT_DRIVEN:-0}" == 1 ]]; then
  edtt_transport+=(--event-driven)
  edtt_device+=(-edtt-wake-peer=0)
fi

Execute ./src/edttool.py -s=${SIMULATION_ID} -d=0 --transport bsim \
  -T gatt_verification -C "${CWD}/gatt.llcp.test_list" -v=${VERBOSITY_LEVEL} \
   -D=2 -devs 1 2 -RxWait=2.5e3 "${edtt_transport[@]}"

cd ${BSIM_OUT_PATH}/bin

Execute \
 ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_edtt_hci_test_app_prj_tst_llcp_conf\
  -s=${SIMULATION_ID} -d=1 -v=${VERBOSITY_LEVEL} -RealEncryption=1 \
  "${edtt_device[@]}"

Execute \
 ./bs_${BOARD_TS}_tests_bsim_bluetooth_ll_edtt_gatt_test_app_prj_llcp_conf\
  -s=${SIMULATION_ID} -d=2 -v=${VERBOSITY_LEVEL} -RealEncryption=1 \
  "${edtt_device[@]}"

Execute ./bs_2G4_phy_v1 -v=${VERBOSITY_LEVEL} -s=${SIMULATION_ID} \
  -D=3 -sim_length=3600e6 $@

wait_for_background_jobs
