/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef USBH_XFER_TEST_EVT_H
#define USBH_XFER_TEST_EVT_H

struct usb_device;

enum usbh_xfer_test_evt {
	EVT_OP_GET = 1,
	EVT_XFER_ENQUEUE,
	EVT_XFER_HELD,
	EVT_DISCONNECT_THREAD_START,
	EVT_DISCONNECTING,
	EVT_LIST_REMOVE,
	EVT_DEQUEUE_REQUEST,
	EVT_DRAIN_WAIT_ENTER,
	EVT_TEST_COMPLETION_TRIGGER,
	EVT_UHC_RETURN,
	EVT_COMPLETION_SHIM,
	EVT_ORIGINAL_CALLBACK,
	EVT_FINALIZE_WIN,
	EVT_OP_PUT,
	EVT_ACTIVE_OPS_ZERO,
	EVT_DRAIN_SEM_GIVE,
	EVT_DRAIN_WAIT_RETURN,
	EVT_UHC_DEVICE_FREE,
	EVT_DISCONNECT_COMPLETE,
};

void usbh_xfer_test_evt_reset(void);
void usbh_xfer_test_evt_record(enum usbh_xfer_test_evt id);
unsigned int usbh_xfer_test_evt_count(void);
enum usbh_xfer_test_evt usbh_xfer_test_evt_at(unsigned int idx);

#if defined(CONFIG_ZTEST)
void usbh_xfer_test_evt_on_op_put(struct usb_device *udev);
void usbh_xfer_test_evt_on_drain_wait_enter(struct usb_device *udev);
void usbh_xfer_test_evt_on_drain_wait_return(struct usb_device *udev);
#endif

#endif /* USBH_XFER_TEST_EVT_H */
