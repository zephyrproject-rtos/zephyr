# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: Apache-2.0

set(SUPPORTED_EMU_PLATFORMS qemu)

set(QEMU_CPU_TYPE cortex-a7)

set(QEMU_BOARD_FLAGS
  -cpu ${QEMU_CPU_TYPE}
  -machine virt,gic-version=3
  )

include(${ZEPHYR_BASE}/boards/common/qemu.board.cmake)
