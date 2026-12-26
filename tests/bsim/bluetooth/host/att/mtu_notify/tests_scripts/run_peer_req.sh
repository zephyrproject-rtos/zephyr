#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

set -eu

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

dev_exe=bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf

cd "${BSIM_OUT_PATH}/bin"

run_case() (
	local role="$1"
	local peer="$2"
	shift 2

	simulation_id="${BOARD_TS}_${role}"
	Execute ./${dev_exe} -v=2 -s=${simulation_id} -d=0 -testid=${role}
	Execute ./${dev_exe} -v=2 -s=${simulation_id} -d=1 -testid=${peer}
	Execute ./bs_2G4_phy_v1 -v=2 -s=${simulation_id} -D=2 -sim_length=10e6 "$@"
	wait_for_background_jobs
)

run_case mtu_notify_peer_req_central mtu_notify_peer_req_peripheral "$@"
run_case mtu_notify_write_central mtu_notify_peer_req_peripheral "$@"
run_case mtu_notify_full_queue_central mtu_notify_peripheral "$@"
run_case mtu_cancel_central mtu_notify_peripheral "$@"
run_case mtu_notify_no_exchange_central mtu_notify_peripheral "$@"
run_case mtu_notify_batch_central mtu_notify_peripheral "$@"
run_case mtu_notify_updated_central mtu_notify_peripheral "$@"
