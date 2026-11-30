/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_QCOM_QCR373_SOC_H_
#define ZEPHYR_SOC_QCOM_QCR373_SOC_H_

#include <bflb_soc.h>
#include <stdint.h>
#include <zephyr/toolchain.h>

#define QCR373_CORE_AP  0U
#define QCR373_CORE_NP  1U
#define QCR373_CORE_MAX 2U

/**
 * Get the type of the CPU core executing this code.
 *
 * @retval QCR373_CORE_AP Application processor.
 * @retval QCR373_CORE_NP Network processor.
 * @retval QCR373_CORE_MAX Unrecognized core ID.
 */
uint8_t qcr373_get_core_type(void);

/* Trigger an AP, system or chip reset from the AP. */
FUNC_NORETURN void qcr373_reset_ap(uint32_t id);

#endif /* ZEPHYR_SOC_QCOM_QCR373_SOC_H_ */
