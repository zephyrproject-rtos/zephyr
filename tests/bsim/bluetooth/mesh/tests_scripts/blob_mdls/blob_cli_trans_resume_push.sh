#!/usr/bin/env bash
# Copyright 2022 Nordic Semiconductor
# SPDX-License-Identifier: Apache-2.0

source $(dirname "${BASH_SOURCE[0]}")/../../_mesh_test.sh

# Test that BLOB Client can resume a suspended BLOB Transfer in Push mode
RunTest blob_resume_push blob_cli_trans_resume blob_srv_trans_resume

# Restart the suspended block with fewer chunks.
RunTest blob_resume_chunk_size_push \
    blob_cli_trans_resume blob_srv_trans_resume -- \
    -argstest change-chunk-size=1
