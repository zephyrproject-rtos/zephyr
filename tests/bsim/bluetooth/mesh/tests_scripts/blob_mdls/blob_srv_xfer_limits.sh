#!/usr/bin/env bash
# Copyright 2026 Nordic Semiconductor
# SPDX-License-Identifier: Apache-2.0

source $(dirname "${BASH_SOURCE[0]}")/../../_mesh_test.sh

# Test verifies that the BLOB Transfer Server:
#   - ignores a BLOB Transfer Start with a Prohibited Client MTU Size
#     (0x0000-0x0013, MshMBTv1.0 3.2.5) or a Prohibited BLOB Size (0,
#     MshMBTv1.0 3.1.1.2);
#   - derives the Transfer Max BLOB Size, Transfer Max Block Size Log and
#     Transfer Max Total Blocks from the minimum Client MTU Size and rejects a
#     BLOB Transfer Start exceeding them (MshMBTv1.0 5.3.2, Table 5.9);
#   - derives the Transfer Max Chunk Size and Transfer Max Total Chunks from the
#     minimum Client MTU Size and rejects a BLOB Block Start exceeding them;
#   - accepts a BLOB Block Start whose chunk count equals the server's Max Total
#     Chunks and rejects one with a smaller Chunk Size.
#
# Node layout:
#   Device 0: Mock BLOB Transfer Client (0x0001). A model with the BLOB
#             Transfer Client ID that sends raw messages and records the
#             BLOB Transfer Status and BLOB Block Status responses.
#   Device 1: BLOB Transfer Server (0x0002) waiting for BLOB ID 1.
#   Device 2: Same as device 1 (0x0003).
#
# Test procedure:
# 1. All devices provision and configure themselves. Both servers call
#    bt_mesh_blob_srv_recv() for BLOB ID 1.
# 2. The client sends BLOB Transfer Start in Push mode to 0x0002 with Client
#    MTU Size 0x0005, then 0x0013, then with Client MTU Size 0x0014 and BLOB
#    Size 0. Test asserts that no response arrives.
# 3. The client sends BLOB Transfer Start to 0x0002 with Client MTU Size 0x0014,
#    for which the Transfer Max BLOB Size is 8192, the Transfer Max Block Size
#    Log is 10 and the Transfer Max Total Blocks is 8:
#      - BLOB Size 8193, Block Size Log 10: test asserts BLOB Too Large;
#      - BLOB Size 2048, Block Size Log 11: test asserts Invalid Block Size;
#      - BLOB Size 8192, Block Size Log 9 (16 blocks): test asserts Invalid
#        Parameter;
#      - BLOB Size 8192, Block Size Log 10 (8 blocks): test asserts Status
#        Success.
# 4. The client sends BLOB Block Start to 0x0002 with Chunk Size 18 (above the
#    Transfer Max Chunk Size of 17), then with a Chunk Size giving more than
#    112 chunks (the Transfer Max Total Chunks). Test asserts Invalid Chunk Size
#    for both. The smallest valid Chunk Size gets Status Success and the Block
#    Status reports all chunks missing.
# 5. The client sends BLOB Transfer Start to 0x0003 with Client MTU Size 0xffff
#    and the maximum block size. Test asserts Status Success.
# 6. The client sends BLOB Block Start to 0x0003 with a Chunk Size one below the
#    one giving exactly CONFIG_BT_MESH_BLOB_CHUNK_COUNT_MAX chunks, then with
#    that Chunk Size. Test asserts Invalid Chunk Size, then Status Success with
#    all chunks missing.

# The test instance sequence must stay as it is due to addressing scheme
RunTest blob_srv_xfer_limits \
	blob_cli_xfer_limits blob_srv_fail_on_nothing blob_srv_fail_on_nothing
