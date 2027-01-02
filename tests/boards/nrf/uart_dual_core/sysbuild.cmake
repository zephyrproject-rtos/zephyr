# Copyright (c) 2026 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

# The same application is built for both cores. Application core boots the remote core
# (FLPR on nRF54L series, radio core on nRF54H20).

# This file is included for each image that uses this source directory, including the remote
# one added below.

ExternalZephyrProject_Add(
  APPLICATION remote
  SOURCE_DIR  ${APP_DIR}/remote
  BOARD ${SB_CONFIG_REMOTE_BOARD}
  BOARD_REVISION ${BOARD_REVISION}
)
