# Copyright (c) 2026 Intel Corporation
# SPDX-License-Identifier: Apache-2.0

set(SUPPORTED_EMU_PLATFORMS custom)

set(XTENSA_SIMULATOR xt-run CACHE STRING "Xtensa simulator executable or path")
set(XTENSA_SIMULATOR_CYCLE_LIMIT 1000000000 CACHE STRING "Maximum simulated cycles")
set(XTENSA_SIMULATOR_FLAGS "" CACHE STRING "Additional Xtensa simulator arguments")

add_custom_target(run_custom
  COMMAND ${XTENSA_SIMULATOR}
    --exit_with_target_code
    --cycle_limit=${XTENSA_SIMULATOR_CYCLE_LIMIT}
    ${XTENSA_SIMULATOR_FLAGS}
    ${APPLICATION_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME}
  DEPENDS ${APPLICATION_BINARY_DIR}/zephyr/${KERNEL_ELF_NAME}
  WORKING_DIRECTORY ${APPLICATION_BINARY_DIR}
  USES_TERMINAL
  VERBATIM
)
