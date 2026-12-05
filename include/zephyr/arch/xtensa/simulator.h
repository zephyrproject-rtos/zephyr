/*
 * Copyright (c) 2026 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_XTENSA_SIMULATOR_H_
#define ZEPHYR_INCLUDE_ARCH_XTENSA_SIMULATOR_H_

#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Terminate the Xtensa instruction-set simulator through a SIMCALL.
 *
 * Available when CONFIG_SIMULATOR_XTENSA is enabled. The simulator must be
 * invoked with --exit_with_target_code to propagate the target's exit status.
 *
 * @param return_code Exit status to report to the simulator.
 */
FUNC_NORETURN void xtensa_simulator_exit(int return_code);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_ARCH_XTENSA_SIMULATOR_H_ */
