/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef USBH_XFER_TEST_EVT_H
#define USBH_XFER_TEST_EVT_H

enum usbh_xfer_test_evt {
	EVT_TEST_COMPLETION_TRIGGER = 1,
	EVT_UHC_RETURN,
	EVT_XFER_HELD,
	EVT_XFER_ENQUEUE,
	EVT_ORIGINAL_CALLBACK,
	EVT_DISCONNECT_THREAD_START,
	EVT_DISCONNECT_COMPLETE,
	EVT_DISCONNECTING,
	EVT_COMPLETION_SHIM,
	EVT_OP_PUT,
	EVT_DRAIN_WAIT_RETURN,
};

void usbh_xfer_test_evt_reset(void);
void usbh_xfer_test_evt_record(enum usbh_xfer_test_evt id);
unsigned int usbh_xfer_test_evt_count(void);
enum usbh_xfer_test_evt usbh_xfer_test_evt_at(unsigned int idx);

#endif /* USBH_XFER_TEST_EVT_H */
