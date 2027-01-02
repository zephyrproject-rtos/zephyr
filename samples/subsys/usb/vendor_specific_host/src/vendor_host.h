/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VENDOR_HOST_H_
#define VENDOR_HOST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "usbh_device.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VENDOR_VID 0x2FE3
#define VENDOR_PID 0xFFFF

bool vendor_is_connected(void);
uint32_t vendor_get_probe_count(void);
uint32_t vendor_get_remove_count(void);

/*
 * Transfer ownership:
 *
 * The completion callback receives the allocated transfer directly and is
 * responsible for freeing transfer->buf, if present, and releasing the
 * transfer with uhc_xfer_unref().
 *
 * callback_data is stored in transfer->priv and must remain valid until
 * completion. Explicit cancellation and concurrent-transfer tracking are
 * outside the scope of this demonstration.
 */

int vendor_bulk_write(uint8_t endpoint_id, const uint8_t *buffer, size_t buffer_length,
		      usbh_udev_cb_t callback, void *callback_data);

int vendor_intr_write(uint8_t endpoint_id, const uint8_t *buffer, size_t buffer_length,
		      usbh_udev_cb_t callback, void *callback_data);

int vendor_bulk_read(uint8_t endpoint_id, size_t buffer_length, usbh_udev_cb_t callback,
		     void *callback_data);

int vendor_intr_read(uint8_t endpoint_id, size_t buffer_length, usbh_udev_cb_t callback,
		     void *callback_data);

#ifdef __cplusplus
}
#endif

#endif /* VENDOR_HOST_H_ */
