/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "usbh_xfer_lifetime.h"
#include "usbh_device_lifecycle.h"

#define USBH_XFER_SUB_DEVICE_OP BIT(0)
#define USBH_XFER_SUB_FINALIZED BIT(1)

struct usbh_xfer_sub {
	struct usb_device *udev;
	usbh_udev_cb_t orig_cb;
	void *orig_priv;
	atomic_t flags;
};

#if !defined(CONFIG_UHC_XFER_COUNT) || (CONFIG_UHC_XFER_COUNT < 1)
#define USBH_XFER_SUB_POOL_SIZE 8
#else
#define USBH_XFER_SUB_POOL_SIZE CONFIG_UHC_XFER_COUNT
#endif

K_MEM_SLAB_DEFINE_STATIC_TYPE(usbh_xfer_sub_slab, struct usbh_xfer_sub, USBH_XFER_SUB_POOL_SIZE);

static struct usbh_xfer_sub *sub_alloc(void)
{
	struct usbh_xfer_sub *sub = NULL;

	if (k_mem_slab_alloc(&usbh_xfer_sub_slab, (void **)&sub, K_NO_WAIT) != 0) {
		return NULL;
	}

	return sub;
}

static void sub_free(struct usbh_xfer_sub *sub)
{
	k_mem_slab_free(&usbh_xfer_sub_slab, (void *)sub);
}

#if defined(CONFIG_ZTEST)
__weak void usbh_xfer_test_evt_on_completion_shim(void)
{
}

__weak void usbh_xfer_test_evt_on_finalize_win(void)
{
}
#endif

static int usbh_xfer_complete_shim(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(udev);

#if defined(CONFIG_ZTEST)
	usbh_xfer_test_evt_on_completion_shim();
#endif

	return usbh_xfer_submission_finalize(xfer, true);
}

static bool submission_claim_finalize(struct usbh_xfer_sub *const sub)
{
	atomic_val_t prev = atomic_or(&sub->flags, USBH_XFER_SUB_FINALIZED);

	return (prev & USBH_XFER_SUB_FINALIZED) == 0;
}

int usbh_xfer_submission_finalize(struct uhc_transfer *const xfer, bool invoke_cb)
{
	struct usbh_xfer_sub *sub;
	struct usb_device *udev;
	usbh_udev_cb_t orig_cb;
	void *orig_priv;
	bool device_op;
	int ret = 0;

	if (xfer == NULL || xfer->cb != usbh_xfer_complete_shim) {
		return 0;
	}

	sub = xfer->priv;
	if (sub == NULL) {
		return 0;
	}

	if (!submission_claim_finalize(sub)) {
		return 0;
	}

#if defined(CONFIG_ZTEST)
	usbh_xfer_test_evt_on_finalize_win();
#endif

	udev = sub->udev;
	orig_cb = sub->orig_cb;
	orig_priv = sub->orig_priv;
	device_op = (atomic_get(&sub->flags) & USBH_XFER_SUB_DEVICE_OP) != 0U;

	xfer->cb = orig_cb;
	xfer->priv = orig_priv;

	if (invoke_cb && orig_cb != NULL) {
		ret = orig_cb(udev, xfer);
	}

	if (device_op) {
		usbh_device_op_put(udev);
	}

	sub_free(sub);

	return ret;
}

void usbh_xfer_submission_rollback(struct uhc_transfer *const xfer)
{
	struct usbh_xfer_sub *sub;
	struct usb_device *udev;
	bool device_op;

	if (xfer == NULL || xfer->cb != usbh_xfer_complete_shim) {
		return;
	}

	sub = xfer->priv;
	if (sub == NULL) {
		return;
	}

	if (!submission_claim_finalize(sub)) {
		return;
	}

	udev = sub->udev;
	device_op = (atomic_get(&sub->flags) & USBH_XFER_SUB_DEVICE_OP) != 0U;

	xfer->cb = sub->orig_cb;
	xfer->priv = sub->orig_priv;

	if (device_op) {
		usbh_device_op_put(udev);
	}

	sub_free(sub);
}

int usbh_xfer_submit(const struct usb_device *udev, struct uhc_transfer *const xfer,
		     bool outer_op_held)
{
	struct usbh_xfer_sub *sub;
	struct usbh_context *const ctx = udev->ctx;
	bool device_op = false;
	bool wrapped;
	int err;

	if (!usbh_device_accepts_io(udev, &err)) {
		return err;
	}

	if (!outer_op_held) {
		err = usbh_device_op_get((struct usb_device *)udev);
		if (err != 0) {
			return err;
		}
		device_op = true;
	}

	wrapped = xfer->cb != NULL || device_op;
	if (wrapped) {
		sub = sub_alloc();
		if (sub == NULL) {
			if (device_op) {
				usbh_device_op_put((struct usb_device *)udev);
			}
			return -ENOMEM;
		}

		sub->udev = (struct usb_device *)udev;
		sub->orig_cb = xfer->cb;
		sub->orig_priv = xfer->priv;
		atomic_set(&sub->flags, device_op ? USBH_XFER_SUB_DEVICE_OP : 0U);
		xfer->cb = usbh_xfer_complete_shim;
		xfer->priv = sub;
	}

	err = uhc_ep_enqueue(ctx->dev, xfer);
	if (err != 0) {
		if (wrapped) {
			usbh_xfer_submission_rollback(xfer);
		} else if (device_op) {
			usbh_device_op_put((struct usb_device *)udev);
		}
		return err;
	}

	return 0;
}
