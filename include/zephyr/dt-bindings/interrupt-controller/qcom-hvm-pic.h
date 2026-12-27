/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Devicetree constants for the virtual interrupts of HVM guests.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_INTERRUPT_CONTROLLER_QCOM_HVM_PIC_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_INTERRUPT_CONTROLLER_QCOM_HVM_PIC_H_

/** Virtual interrupt that HVM raises when the guest timer expires */
#define HVM_IRQ_TIMER 12

/**
 * @brief Virtual interrupt of an L2VIC line.
 *
 * The HVM loadlinux boot loader passes L2VIC line @p n to the guest as
 * virtual interrupt 32 + @p n.
 *
 * @param n L2VIC line number.
 */
#define HVM_IRQ_L2VIC(n) (32 + (n))

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_INTERRUPT_CONTROLLER_QCOM_HVM_PIC_H_ */
