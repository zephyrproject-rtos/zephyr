/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_INPUT_QCR373_IR_H_
#define ZEPHYR_INCLUDE_DRIVERS_INPUT_QCR373_IR_H_

#include <stdint.h>
#include <zephyr/device.h>

/**
 * @defgroup qcr373_ir Qualcomm QCR373 infrared transceiver
 * @{
 */

/**
 * @brief Send a complete 32-bit NEC frame.
 *
 * Call from a thread. The call waits for transmission to finish.
 *
 * @param dev Ready QCR373 IR device.
 * @param frame Raw NEC frame, with the first transmitted bit at bit 0.
 *              The caller supplies all four bytes, including any complements.
 *
 * @retval 0 Frame transmitted.
 * @retval -ENOTSUP Transmission is disabled for this device.
 * @retval -EBUSY A transmission is already in progress.
 * @retval -EIO The transmit FIFO was unavailable after clearing it.
 * @retval -ETIMEDOUT Transmission did not complete within 100 ms.
 */
int qcr373_ir_send_nec(const struct device *dev, uint32_t frame);

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_INPUT_QCR373_IR_H_ */
