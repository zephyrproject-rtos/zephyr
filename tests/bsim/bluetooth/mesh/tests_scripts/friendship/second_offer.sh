#!/usr/bin/env bash
# Copyright 2026 Nordic Semiconductor
# SPDX-License-Identifier: Apache-2.0

source $(dirname "${BASH_SOURCE[0]}")/../../_mesh_test.sh

# Check that an LPN ignores a second Friend Offer received while the Friend Poll
# for the first one is queued. The first offer comes from a friend node, the second
# one is injected from another address.
RunTest mesh_friendship_second_offer \
	friendship_friend_est \
	friendship_lpn_second_offer
