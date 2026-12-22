/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_TIMER_HEXAGON_TIMER_H_
#define ZEPHYR_DRIVERS_TIMER_HEXAGON_TIMER_H_

#include <zephyr/devicetree.h>

/* Virtual interrupt HVM raises when the timer expires */
#define HEXAGON_TIMER_IRQ          DT_IRQN(DT_INST(0, qcom_hvm_timer))
#define HEXAGON_TIMER_IRQ_PRIORITY CONFIG_HEXAGON_TIMER_PRIORITY

#endif /* ZEPHYR_DRIVERS_TIMER_HEXAGON_TIMER_H_ */
