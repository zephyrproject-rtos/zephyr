/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/usb/uhc.h>

#include <usbh_device.h>
#include <usbh_device_lifecycle.h>
#include <usbh_host.h>
#include <usbh_test_common.h>
#include <usbh_vrt_test.h>
#include <usbh_xfer_lifetime.h>

#include "usbh_xfer_test_evt.h"

static atomic_t orig_cb_count;
static atomic_t resubmit_attempts;
static atomic_t disconnect_done;
static K_SEM_DEFINE(disconnect_wait, 0, 1);

K_THREAD_STACK_DEFINE(disconnect_stack_a, 2048);
K_THREAD_STACK_DEFINE(disconnect_stack_b, 2048);
K_THREAD_STACK_DEFINE(disconnect_stack_c, 2048);
K_THREAD_STACK_DEFINE(disconnect_stack_d, 2048);
K_THREAD_STACK_DEFINE(drain_wait_stack, 1024);

static void xfer_hooks_reset(void)
{
	usbh_vrt_test_hooks_reset();
	usbh_xfer_test_evt_reset();
	atomic_clear(&orig_cb_count);
	atomic_clear(&resubmit_attempts);
	atomic_clear(&disconnect_done);
	k_sem_reset(&disconnect_wait);
}

static int generic_xfer_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	ARG_UNUSED(udev);
	ARG_UNUSED(xfer);

	usbh_xfer_test_evt_record(EVT_ORIGINAL_CALLBACK);
	atomic_inc(&orig_cb_count);
	return 0;
}

static int resubmit_xfer_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	int err;

	usbh_xfer_test_evt_record(EVT_ORIGINAL_CALLBACK);
	atomic_inc(&orig_cb_count);
	err = usbh_xfer_enqueue(udev, xfer);
	atomic_inc(&resubmit_attempts);
	return err;
}

static void disconnect_entry(void *udev_ptr, void *unused1, void *unused2)
{
	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	usbh_xfer_test_evt_record(EVT_DISCONNECT_THREAD_START);
	usbh_device_disconnect(uhs_ctx, udev_ptr);
	usbh_xfer_test_evt_record(EVT_DISCONNECT_COMPLETE);
	atomic_set(&disconnect_done, 1);
	k_sem_give(&disconnect_wait);
}

static struct usb_device *alloc_test_dev(uint8_t port)
{
	return usbh_device_alloc_port(uhs_ctx, NULL, port);
}

static void wait_disconnecting(struct usb_device *udev)
{
	int64_t end = k_uptime_get() + 2000;

	while (!atomic_test_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING)) {
		zassert_true(k_uptime_get() < end, "disconnect did not start");
		k_msleep(1);
	}

	usbh_xfer_test_evt_record(EVT_DISCONNECTING);
}

static void wait_callback_since(atomic_val_t *since)
{
	int64_t end = k_uptime_get() + 2000;

	while (atomic_get(&orig_cb_count) == *since) {
		zassert_true(k_uptime_get() < end, "host did not run completion callback");
		k_msleep(1);
	}

	*since = atomic_get(&orig_cb_count);
}

static void release_xfer_after_terminal(struct uhc_transfer *xfer)
{
	/*
	 * Match Chapter 9: uhc_xfer_return() drops the enqueue reference; the
	 * submitter drops the allocation reference after the callback runs.
	 */
	(void)uhc_xfer_unref(xfer);
}

static bool evt_seen(enum usbh_xfer_test_evt id)
{
	unsigned int n = usbh_xfer_test_evt_count();

	for (unsigned int i = 0; i < n; i++) {
		if (usbh_xfer_test_evt_at(i) == id) {
			return true;
		}
	}
	return false;
}

ZTEST(usbh_test, test_pending_xfer_blocks_disconnect)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer;
	struct k_thread disconnect_thr;
	int err;

	xfer_hooks_reset();
	udev = alloc_test_dev(30U);
	zassert_not_null(udev);

	xfer = usbh_xfer_alloc(udev, 0x00U, generic_xfer_cb, NULL);
	zassert_not_null(xfer);

	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
	err = usbh_xfer_enqueue(udev, xfer);
	usbh_xfer_test_evt_record(EVT_XFER_ENQUEUE);
	zassert_ok(err);
	zassert_equal(atomic_get(&udev->active_ops), 1);

	k_thread_create(&disconnect_thr, disconnect_stack_a,
			K_THREAD_STACK_SIZEOF(disconnect_stack_a), disconnect_entry, udev, NULL,
			NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	wait_disconnecting(udev);

	zassert_false(usbh_device_accepts_io(udev, NULL));
	zassert_equal(atomic_get(&disconnect_done), 0);
	zassert_equal(atomic_get(&udev->active_ops), 1);

	{
		atomic_val_t cb_seen = 0;

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer);
	}

	zassert_ok(k_sem_take(&disconnect_wait, K_SECONDS(2)));
	zassert_ok(k_thread_join(&disconnect_thr, K_SECONDS(2)));

	zassert_equal(atomic_get(&disconnect_done), 1);
	zassert_equal(atomic_get(&orig_cb_count), 1);
	zassert_true(evt_seen(EVT_UHC_RETURN));
	zassert_true(evt_seen(EVT_COMPLETION_SHIM));
	zassert_true(evt_seen(EVT_OP_PUT));
	zassert_true(evt_seen(EVT_DRAIN_WAIT_RETURN));
}

ZTEST(usbh_test, test_enqueue_failure_rollback)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer;
	usbh_udev_cb_t save_cb;
	void *save_priv;
	int err;

	xfer_hooks_reset();
	udev = alloc_test_dev(31U);
	zassert_not_null(udev);

	xfer = usbh_xfer_alloc(udev, 0x00U, generic_xfer_cb, (void *)0x1);
	zassert_not_null(xfer);
	save_cb = xfer->cb;
	save_priv = xfer->priv;

	usbh_vrt_test_set_enqueue_err(-EIO);
	err = usbh_xfer_enqueue(udev, xfer);
	zassert_equal(err, -EIO);
	zassert_equal(xfer->cb, save_cb);
	zassert_equal(xfer->priv, save_priv);
	zassert_equal(atomic_get(&udev->active_ops), 0);
	zassert_equal(atomic_get(&orig_cb_count), 0);

	(void)uhc_xfer_unref(xfer);
	usbh_vrt_test_hooks_reset();
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_delayed_cancel_completion)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer;
	struct k_thread disconnect_thr;

	xfer_hooks_reset();
	udev = alloc_test_dev(32U);
	zassert_not_null(udev);
	xfer = usbh_xfer_alloc(udev, 0x00U, generic_xfer_cb, NULL);
	zassert_not_null(xfer);

	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
	zassert_ok(usbh_xfer_enqueue(udev, xfer));

	k_thread_create(&disconnect_thr, disconnect_stack_b,
			K_THREAD_STACK_SIZEOF(disconnect_stack_b), disconnect_entry, udev, NULL,
			NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	wait_disconnecting(udev);

	zassert_equal(atomic_get(&disconnect_done), 0);
	zassert_true(atomic_get(&udev->active_ops) > 0);

	usbh_xfer_test_evt_record(EVT_DEQUEUE_REQUEST);
	(void)usbh_xfer_dequeue(udev, xfer);
	zassert_equal(atomic_get(&disconnect_done), 0);

	{
		atomic_val_t cb_seen = 0;

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, -ECONNRESET);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer);
	}

	zassert_ok(k_sem_take(&disconnect_wait, K_SECONDS(2)));
	k_thread_join(&disconnect_thr, K_SECONDS(2));

	zassert_equal(atomic_get(&disconnect_done), 1);
	zassert_equal(atomic_get(&orig_cb_count), 1);
}

ZTEST(usbh_test, test_resubmit_rejected_after_disconnecting)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer;
	struct k_thread disconnect_thr;
	atomic_val_t attempts_before;

	xfer_hooks_reset();
	udev = alloc_test_dev(33U);
	zassert_not_null(udev);
	xfer = usbh_xfer_alloc(udev, 0x00U, resubmit_xfer_cb, NULL);
	zassert_not_null(xfer);

	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
	zassert_ok(usbh_xfer_enqueue(udev, xfer));

	k_thread_create(&disconnect_thr, disconnect_stack_c,
			K_THREAD_STACK_SIZEOF(disconnect_stack_c), disconnect_entry, udev, NULL,
			NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	wait_disconnecting(udev);

	attempts_before = atomic_get(&resubmit_attempts);

	{
		atomic_val_t cb_seen = 0;

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer);
	}

	zassert_ok(k_sem_take(&disconnect_wait, K_SECONDS(2)));
	k_thread_join(&disconnect_thr, K_SECONDS(2));

	zassert_equal(atomic_get(&resubmit_attempts), attempts_before + 1);
	zassert_equal(atomic_get(&disconnect_done), 1);
}

ZTEST(usbh_test, test_double_finalize_is_idempotent)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer;

	xfer_hooks_reset();
	udev = alloc_test_dev(35U);
	zassert_not_null(udev);
	xfer = usbh_xfer_alloc(udev, 0x00U, generic_xfer_cb, NULL);
	zassert_not_null(xfer);

	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
	zassert_ok(usbh_xfer_enqueue(udev, xfer));

	(void)usbh_xfer_submission_finalize(xfer, true);
	(void)usbh_xfer_submission_finalize(xfer, true);

	zassert_equal(atomic_get(&orig_cb_count), 1);
	zassert_equal(atomic_get(&udev->active_ops), 0);

	usbh_vrt_test_hooks_reset();
	usbh_device_disconnect(uhs_ctx, udev);
}

ZTEST(usbh_test, test_multiple_pending_xfers_drain)
{
	struct usb_device *udev;
	struct uhc_transfer *xfer[3];
	struct k_thread disconnect_thr;

	xfer_hooks_reset();
	udev = alloc_test_dev(34U);
	zassert_not_null(udev);

	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
	for (int i = 0; i < 3; i++) {
		xfer[i] = usbh_xfer_alloc(udev, 0x00U, generic_xfer_cb, NULL);
		zassert_not_null(xfer[i]);
		zassert_ok(usbh_xfer_enqueue(udev, xfer[i]));
	}
	zassert_equal(atomic_get(&udev->active_ops), 3);

	k_thread_create(&disconnect_thr, disconnect_stack_d,
			K_THREAD_STACK_SIZEOF(disconnect_stack_d), disconnect_entry, udev, NULL,
			NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	wait_disconnecting(udev);
	zassert_equal(atomic_get(&disconnect_done), 0);

	{
		atomic_val_t cb_seen = 0;

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer[0], 0);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer[0]);
	}
	zassert_equal(atomic_get(&disconnect_done), 0);
	zassert_equal(atomic_get(&udev->active_ops), 2);

	{
		atomic_val_t cb_seen = atomic_get(&orig_cb_count);

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer[1], 0);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer[1]);
	}
	zassert_equal(atomic_get(&disconnect_done), 0);
	zassert_equal(atomic_get(&udev->active_ops), 1);

	{
		atomic_val_t cb_seen = atomic_get(&orig_cb_count);

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer[2], 0);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer[2]);
	}
	zassert_ok(k_sem_take(&disconnect_wait, K_SECONDS(2)));
	k_thread_join(&disconnect_thr, K_SECONDS(2));

	zassert_equal(atomic_get(&disconnect_done), 1);
	zassert_equal(atomic_get(&orig_cb_count), 3);
}

ZTEST(usbh_test, test_submit_disconnect_stress_100)
{
	unsigned int i;

	for (i = 0U; i < 100U; i++) {
		struct usb_device *udev;
		struct uhc_transfer *xfer;
		struct k_thread disconnect_thr;
		atomic_val_t cb_seen = 0;

		xfer_hooks_reset();
		udev = alloc_test_dev(42U);
		zassert_not_null(udev);

		xfer = usbh_xfer_alloc(udev, 0x00U, generic_xfer_cb, NULL);
		zassert_not_null(xfer, "iteration %u xfer_alloc failed", i);

		usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
		zassert_ok(usbh_xfer_enqueue(udev, xfer));
		zassert_equal(atomic_get(&udev->active_ops), 1);

		k_thread_create(&disconnect_thr, disconnect_stack_a,
				K_THREAD_STACK_SIZEOF(disconnect_stack_a), disconnect_entry, udev,
				NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

		wait_disconnecting(udev);
		zassert_equal(atomic_get(&disconnect_done), 0);

		usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
		wait_callback_since(&cb_seen);
		release_xfer_after_terminal(xfer);
		zassert_ok(k_sem_take(&disconnect_wait, K_SECONDS(2)));
		k_thread_join(&disconnect_thr, K_SECONDS(2));
		zassert_equal(atomic_get(&orig_cb_count), 1);
	}
}

ZTEST(usbh_test, test_drain_no_lost_wakeup_before_wait)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 50U);

	zassert_not_null(udev);
	zassert_ok(usbh_device_op_get(udev));
	usbh_device_op_put(udev);
	(void)usbh_device_lifecycle_begin_disconnect(udev);
	usbh_device_lifecycle_wait_drained(udev);
	atomic_clear_bit(&udev->lifecycle, USBH_DEV_LC_DISCONNECTING);
	usbh_device_disconnect(uhs_ctx, udev);
}

static K_SEM_DEFINE(drain_wait_done, 0, 1);

static void drain_wait_entry(void *udev_ptr, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	usbh_device_lifecycle_wait_drained(udev_ptr);
	k_sem_give(&drain_wait_done);
}

ZTEST(usbh_test, test_drain_no_lost_wakeup_after_wait)
{
	struct usb_device *udev = usbh_device_alloc_port(uhs_ctx, NULL, 51U);
	struct k_thread thr;

	zassert_not_null(udev);
	k_sem_reset(&drain_wait_done);
	zassert_ok(usbh_device_op_get(udev));
	(void)usbh_device_lifecycle_begin_disconnect(udev);

	k_thread_create(&thr, drain_wait_stack, K_THREAD_STACK_SIZEOF(drain_wait_stack),
			drain_wait_entry, udev, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	k_msleep(20);
	usbh_device_op_put(udev);
	zassert_ok(k_sem_take(&drain_wait_done, K_SECONDS(2)));
	zassert_ok(k_thread_join(&thr, K_SECONDS(2)));
	usbh_device_disconnect(uhs_ctx, udev);
}
