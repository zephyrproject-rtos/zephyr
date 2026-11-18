/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef USBH_VRT_TEST_H
#define USBH_VRT_TEST_H

#include <zephyr/drivers/usb/uhc.h>

#define USBH_VRT_ENQUEUE_PROCEED 1
#define USBH_VRT_ENQUEUE_HOLD    0

void usbh_vrt_test_hooks_reset(void);
void usbh_vrt_test_set_enqueue_mode(int mode);
void usbh_vrt_test_set_enqueue_err(int err);
void usbh_vrt_test_hold_xfer(struct uhc_transfer *xfer, bool hold);
void usbh_vrt_test_complete_xfer(const struct device *dev, struct uhc_transfer *xfer, int err);
struct uhc_transfer *usbh_vrt_test_pop_held_xfer(void);

#endif /* USBH_VRT_TEST_H */
