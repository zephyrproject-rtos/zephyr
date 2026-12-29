/** @file
 *  @brief NXP HCI extended API.
 */

/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ZEPHYR_DRIVERS_BLUETOOTH_HCI_NXP_SETUP_H_
#define ZEPHYR_INCLUDE_ZEPHYR_DRIVERS_BLUETOOTH_HCI_NXP_SETUP_H_

#include <zephyr/device.h>

/**
 * @brief Trigger Independent Reset (IR) on NXP Bluetooth controllers.
 *
 * This function initiates an Independent Reset sequence on the NXP Bluetooth
 * controller. Independent Reset allows the Bluetooth controller to be reset
 * and re-initialized without requiring a full system reset. This function waits
 * for the IR acknowledgment; firmware download is deferred until bt_enable().
 *
 * @note This API is only available when @kconfig{CONFIG_HCI_NXP_CONFIG_IR} is enabled.
 *
 * @pre Bluetooth must be disabled before calling this function. Wait for a successful
 *      @ref bt_disable() return so transport RX processing has stopped; a cleared
 *      Host-ready flag alone is insufficient. Do not concurrently enable Bluetooth.
 *
 * @pre The HCI transport must previously have been initialized successfully.
 *
 * @post On successful completion, the IR acknowledgment has been received and
 *       firmware download is pending. The application must call @ref bt_enable()
 *       to download firmware and re-activate Bluetooth. Success here does not
 *       indicate Host readiness or completion of settings loading.
 *
 * @note After reset bytes are transmitted, an error receiving or validating
 *       the acknowledgment does not prove that the controller was not reset.
 *       Prior setup is invalidated. Do not blindly resend IR; the next
 *       @ref bt_enable() may probe the bootloader with bounded receive waits
 *       and protocol retries, without toggling PDN for an unconfirmed reset.
 *       UART polling transmit and configuration have no timeout, so this is
 *       not a hard upper bound on the complete operation.
 *
 * Example usage:
 * @code{.c}
 *     int err;
 *
 *     // Step 1: Disable Bluetooth stack
 *     err = bt_disable();
 *     if (err) {
 *         LOG_ERR("Failed to disable Bluetooth: %d", err);
 *         return err;
 *     }
 *
 *     // Step 2: Trigger Independent Reset
 *     err = bt_nxp_trigger_ir(uart_dev);
 *     if (err) {
 *         LOG_ERR("Failed to trigger IR: %d", err);
 *         return err;
 *     }
 *
 *     // Step 3: Re-enable Bluetooth stack
 *     err = bt_enable(NULL);
 *     if (err) {
 *         LOG_ERR("Failed to re-enable Bluetooth: %d", err);
 *         return err;
 *     }
 * @endcode
 *
 * @param dev Pointer to the UART device structure used for HCI communication.
 *
 * @retval 0 on success.
 * @retval -EAGAIN if Bluetooth is not disabled or the HCI transport has not been initialized.
 * @retval -ENODEV if the UART device is not ready or the feature is not enabled.
 * @retval -EINVAL if dev is not the configured HCI UART or the IR acknowledgment is invalid.
 * @retval other Negative error code if the UART callback cannot be installed or the IR
 *         acknowledgment cannot be received.
 */
int bt_nxp_trigger_ir(const struct device *dev);

#endif /* ZEPHYR_INCLUDE_ZEPHYR_DRIVERS_BLUETOOTH_HCI_NXP_SETUP_H_ */
