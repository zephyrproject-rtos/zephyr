# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

board_runner_args(spsdk "--family=mimx9596" "--containers=two")
include(${ZEPHYR_BASE}/boards/common/spsdk.board.cmake)
