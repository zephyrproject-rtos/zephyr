/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors */

/**
 * @file
 * @brief Internal state for soft Constant Bandwidth Server reservations.
 */

#ifndef ZEPHYR_INCLUDE_KERNEL_CBS_H_
#define ZEPHYR_INCLUDE_KERNEL_CBS_H_

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Internal execution-budget accounting state for a CBS reservation.
 *
 * Callers serialize all access and use a monotonic 64-bit time base in
 * the same units as budget and period. Running intervals charge elapsed
 * time, including interrupt time.
 */
struct z_cbs_account {
	uint64_t deadline;  /**< Absolute server deadline. */
	uint64_t started;   /**< Start of current charged interval. */
	uint64_t last_event; /**< Last accepted accounting timestamp. */
	uint32_t budget;    /**< Execution budget per replenishment. */
	uint32_t period;    /**< Reservation period. */
	uint32_t remaining; /**< Unused execution budget. */
	bool active;        /**< Reservation is runnable or executing. */
	bool running;       /**< Reservation is currently being charged. */
};

#endif /* ZEPHYR_INCLUDE_KERNEL_CBS_H_ */
