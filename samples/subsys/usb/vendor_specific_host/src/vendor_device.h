/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VENDOR_DEVICE_H_
#define VENDOR_DEVICE_H_

#include <zephyr/kernel.h>

/*
 * Initialise and enable the USB device-side stack.
 * Must be called before any host transfers are attempted.
 */
int vendor_device_enable(void);

/*
 * Disable and shut down the USB device-side stack.
 */
int vendor_device_disable(void);

/*
 * Block until the device has finished processing a Bulk OUT command and
 * has queued the corresponding Bulk IN response, or until @p timeout
 * elapses.  Returns 0 on success, -EAGAIN on timeout.
 */
int vendor_device_wait_bulk_out(k_timeout_t timeout);

/*
 * Block until the device has finished processing an Interrupt OUT frame,
 * or until @p timeout elapses.  Returns 0 on success, -EAGAIN on timeout.
 */
int vendor_device_wait_interrupt_out(k_timeout_t timeout);

#endif /* VENDOR_DEVICE_H_ */
