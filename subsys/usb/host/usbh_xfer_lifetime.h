/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_USB_HOST_USBH_XFER_LIFETIME_H
#define ZEPHYR_SUBSYS_USB_HOST_USBH_XFER_LIFETIME_H

#include <stdbool.h>

#include <zephyr/drivers/usb/uhc.h>

#include "usbh_device.h"

/**
 * @brief Enqueue a transfer, optionally accounting device lifetime.
 *
 * When @a outer_op_held is false, one device operation reference is acquired
 * immediately before submission and released at terminal completion (or on
 * immediate enqueue failure). The transfer callback is wrapped so
 * resubmission decisions run while that reference is still held.
 *
 * When @a outer_op_held is true (Chapter 9 request scope), no additional
 * device operation is acquired for this submission.
 */
int usbh_xfer_submit(const struct usb_device *udev, struct uhc_transfer *const xfer,
		     bool outer_op_held);

/**
 * @brief Run terminal bookkeeping for a submission whose callback wrapper is
 * installed ( @c xfer->priv points at submission metadata).
 *
 * Safe to call only from the USB host transfer thread / completion context.
 */
int usbh_xfer_submission_finalize(struct uhc_transfer *const xfer, bool invoke_cb);

/**
 * @brief Release a device operation for a submission that never reached HCD.
 */
void usbh_xfer_submission_rollback(struct uhc_transfer *const xfer);

#endif /* ZEPHYR_SUBSYS_USB_HOST_USBH_XFER_LIFETIME_H */
