#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

# Periodic advertising with chained data: the scanner keeps receiving the data in full when the
# AUX_SYNC_IND has an ADI, while it carries a Channel Map Update Indication, and after the
# indication is removed.

source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

simulation_id="${BOARD_TS}_per_adv_long_data_aux_ptr"
verbosity_level=2

cd ${BSIM_OUT_PATH}/bin

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_adv_periodic_prj_long_data_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=0 \
  -testid=per_adv_long_data_aux_ptr_advertiser

Execute ./bs_${BOARD_TS}_tests_bsim_bluetooth_host_adv_periodic_prj_long_data_conf \
  -v=${verbosity_level} -s=${simulation_id} -d=1 \
  -testid=per_adv_long_data_aux_ptr_sync

Execute ./bs_2G4_phy_v1 -v=${verbosity_level} -s=${simulation_id} \
  -D=2 -sim_length=20e6 $@

wait_for_background_jobs
