/*
 * SPDX-FileCopyrightText: 2026 Muhammad Waleed Badar
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_BCM2835_CPRMAN_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_BCM2835_CPRMAN_H_

/* A clock identifier is the offset of the control register of the clock */
#define BCM2835_CLOCK_VPU   0x008
#define BCM2835_CLOCK_GP0   0x070
#define BCM2835_CLOCK_GP1   0x078
#define BCM2835_CLOCK_GP2   0x080
#define BCM2835_CLOCK_PCM   0x098
#define BCM2835_CLOCK_PWM   0x0a0
#define BCM2835_CLOCK_SMI   0x0b0
#define BCM2835_CLOCK_UART  0x0f0
#define BCM2835_CLOCK_EMMC  0x1c0
#define BCM2711_CLOCK_EMMC2 0x1d0

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_BCM2835_CPRMAN_H_ */
