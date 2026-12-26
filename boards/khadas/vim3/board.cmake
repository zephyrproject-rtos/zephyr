# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

board_runner_args(dfu-util "--pid=1b8e:fada" "--alt=zephyr" "--detach")

include(${ZEPHYR_BASE}/boards/common/dfu-util.board.cmake)
