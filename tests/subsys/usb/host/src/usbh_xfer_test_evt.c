/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/atomic.h>

#include "usbh_xfer_test_evt.h"

#include <usbh_device_lifecycle.h>

#define EVT_LOG_SIZE 64

static atomic_t evt_log[EVT_LOG_SIZE];
static atomic_t evt_idx;

void usbh_xfer_test_evt_reset(void)
{
	atomic_clear(&evt_idx);

	for (size_t i = 0; i < EVT_LOG_SIZE; i++) {
		atomic_clear(&evt_log[i]);
	}
}

void usbh_xfer_test_evt_record(enum usbh_xfer_test_evt id)
{
	unsigned int i = (unsigned int)atomic_inc(&evt_idx) - 1U;

	if (i < EVT_LOG_SIZE) {
		atomic_set(&evt_log[i], (atomic_val_t)id);
	}
}

unsigned int usbh_xfer_test_evt_count(void)
{
	unsigned int n = (unsigned int)atomic_get(&evt_idx);

	return (n > EVT_LOG_SIZE) ? EVT_LOG_SIZE : n;
}

enum usbh_xfer_test_evt usbh_xfer_test_evt_at(unsigned int idx)
{
	if (idx >= EVT_LOG_SIZE) {
		return 0;
	}

	return (enum usbh_xfer_test_evt)atomic_get(&evt_log[idx]);
}

#if defined(CONFIG_ZTEST)
void usbh_xfer_test_evt_on_op_put(struct usb_device *udev)
{
	atomic_val_t ops;

	usbh_xfer_test_evt_record(EVT_OP_PUT);
	ops = atomic_get(&udev->active_ops);
	if (ops == 0) {
		usbh_xfer_test_evt_record(EVT_ACTIVE_OPS_ZERO);
	}
}

void usbh_xfer_test_evt_on_drain_wait_enter(struct usb_device *udev)
{
	ARG_UNUSED(udev);

	usbh_xfer_test_evt_record(EVT_DRAIN_WAIT_ENTER);
}

void usbh_xfer_test_evt_on_drain_wait_return(struct usb_device *udev)
{
	ARG_UNUSED(udev);

	usbh_xfer_test_evt_record(EVT_DRAIN_WAIT_RETURN);
}

void usbh_xfer_test_evt_drain_sem_give(void)
{
	usbh_xfer_test_evt_record(EVT_DRAIN_SEM_GIVE);
}

void usbh_xfer_test_evt_on_completion_shim(void)
{
	usbh_xfer_test_evt_record(EVT_COMPLETION_SHIM);
}

void usbh_xfer_test_evt_on_finalize_win(void)
{
	usbh_xfer_test_evt_record(EVT_FINALIZE_WIN);
}
#endif
