#!/usr/bin/env bash
# Copyright 2024 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

# This script runs the Babblesim CI BT tests.
# It can also be run locally.

export ZEPHYR_BASE="${ZEPHYR_BASE:-${PWD}}"
cd ${ZEPHYR_BASE}

set -uex

TWISTER_OPTIONS="-vv --fixture bsim_multi_test --no-clean --force-color --inline-logs"

${ZEPHYR_BASE}/scripts/twister ${TWISTER_OPTIONS} -T tests/bsim/bluetooth/ -O twister-out-bt

# Also exercise the event-driven EDTT transport on the board that supports its wake IRQ.
EDTT_EVENT_DRIVEN=1 ${ZEPHYR_BASE}/scripts/twister ${TWISTER_OPTIONS} \
    -p nrf52_bsim/native -T tests/bsim/bluetooth/ll/edtt -O twister-out-bt-edtt-wake
