/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_QCR373_CLOCK_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_QCR373_CLOCK_H_

#include <zephyr/dt-bindings/clock/bflb_clock_common.h>

#define QCR373_CLK_IR  (BFLB_CLKID_CLK_PRIVATE + 1)

#define QCR373_PSRAM_CLK_SRC_480M 1
#define QCR373_PSRAM_CLK_SRC_320M 2

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_QCR373_CLOCK_H_ */
