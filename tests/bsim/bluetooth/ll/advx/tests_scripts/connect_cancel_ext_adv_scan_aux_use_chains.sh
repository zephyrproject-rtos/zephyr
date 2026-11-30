#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026 Develco A/S
# SPDX-License-Identifier: Apache-2.0

# connect_cancel_ext_adv.sh with the chain implementation of following
# advertising chains
source ${ZEPHYR_BASE}/tests/bsim/sh_common.source

exe="bs_${BOARD_TS}_$(guess_test_long_name)_prj_conf_overlay-scan_aux_use_chains_conf" \
  sim_suffix=_scan_aux_use_chains \
  "$(dirname "${BASH_SOURCE[0]}")/connect_cancel_ext_adv.sh" "$@"
