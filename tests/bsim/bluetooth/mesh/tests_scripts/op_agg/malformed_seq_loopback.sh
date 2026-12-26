#!/usr/bin/env bash
# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

source $(dirname "${BASH_SOURCE[0]}")/../../_mesh_test.sh

# Test that the Opcode aggregator server ignores a Sequence message with an empty item.
#
# Test procedure:
# 1. The device initializes both Opcode aggregator server and client.
# 2. The device sends a Sequence message with an empty item to its own server on loopback.
# 3. The device starts an Opcode aggregator sequence, populates the buffer and sends it on
#    loopback.
# 4. The device verifies that the sequence is correctly received by the server model.
# 5. The device confirms that the client model received all status messages.
RunTest mesh_op_agg_malformed_seq_loopback \
	op_agg_dut_malformed_seq_loopback
