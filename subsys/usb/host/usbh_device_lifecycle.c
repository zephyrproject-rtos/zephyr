/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "usbh_device_lifecycle.h"

#if defined(CONFIG_ZTEST)
__weak void usbh_xfer_test_evt_on_op_put(struct usb_device *udev)
{
	ARG_UNUSED(udev);
}

__weak void usbh_xfer_test_evt_on_drain_wait_enter(struct usb_device *udev)
{
	ARG_UNUSED(udev);
}

__weak void usbh_xfer_test_evt_on_drain_wait_return(struct usb_device *udev)
{
	ARG_UNUSED(udev);
}

__weak void usbh_xfer_test_evt_drain_sem_give(void)
{
}
#endif

void usbh_device_lifecycle_init(struct usb_device *udev)
{
	atomic_set(&udev->lifecycle, 0);
	atomic_set(&udev->active_ops, 0);
	k_sem_init(&udev->ops_drained, 0, 1);
}

static bool lifecycle_has(const struct usb_device *udev, unsigned int bit)
{
	return (atomic_get(&udev->lifecycle) & BIT(bit)) != 0U;
}

bool usbh_device_accepts_io(const struct usb_device *udev, int *err_out)
{
	int err = 0;

	if (udev == NULL) {
		err = -EINVAL;
		goto out;
	}

	if (lifecycle_has(udev, USBH_DEV_LC_REMOVED)) {
		err = -ENODEV;
		goto out;
	}

	if (lifecycle_has(udev, USBH_DEV_LC_DISCONNECTING)) {
		err = -ESHUTDOWN;
		goto out;
	}

out:
	if (err_out != NULL) {
		*err_out = err;
	}

	return err == 0;
}

void usbh_device_op_put(struct usb_device *udev);

int usbh_device_op_get(struct usb_device *udev)
{
	int err;

	if (!usbh_device_accepts_io(udev, &err)) {
		return err;
	}

	atomic_inc(&udev->active_ops);

	if (!usbh_device_accepts_io(udev, &err)) {
		/*
		 * Disconnect may have started between the two accepts_io() checks.
		 * Must use op_put() so a waiter in usbh_device_lifecycle_wait_drained()
		 * receives ops_drained when this was the last active op.
		 */
		usbh_device_op_put(udev);
		return err;
	}

	return 0;
}

void usbh_device_op_put(struct usb_device *udev)
{
	atomic_val_t previous;

	__ASSERT(atomic_get(&udev->active_ops) > 0, "active_ops underflow");

	previous = atomic_dec(&udev->active_ops);

	if (previous == 1 && atomic_test_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING)) {
		k_sem_give(&udev->ops_drained);
#if defined(CONFIG_ZTEST)
		usbh_xfer_test_evt_drain_sem_give();
#endif
	}
#if defined(CONFIG_ZTEST)
	usbh_xfer_test_evt_on_op_put(udev);
#endif
}

bool usbh_device_lifecycle_begin_disconnect(struct usb_device *udev)
{
	return atomic_test_and_set_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING) == 0;
}

void usbh_device_lifecycle_wait_drained(struct usb_device *udev)
{
#if defined(CONFIG_ZTEST)
	usbh_xfer_test_evt_on_drain_wait_enter(udev);
#endif

	while (atomic_get(&udev->active_ops) > 0) {
		(void)k_sem_take(&udev->ops_drained, K_FOREVER);
	}

#if defined(CONFIG_ZTEST)
	usbh_xfer_test_evt_on_drain_wait_return(udev);
#endif
}

void usbh_device_lifecycle_mark_removed(struct usb_device *udev)
{
	atomic_set_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED);
}
