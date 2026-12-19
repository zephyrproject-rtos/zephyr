#!/usr/bin/env bash
# Copyright 2026 Nordic Semiconductor
# SPDX-License-Identifier: Apache-2.0

source $(dirname "${BASH_SOURCE[0]}")/../../_mesh_test.sh

# TODO: add test script description
#
RunTest mesh_friendship_offer_cycles \
	friendship_lpn_offer_cycles
