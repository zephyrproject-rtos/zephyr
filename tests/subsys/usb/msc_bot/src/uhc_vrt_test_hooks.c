/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/drivers/usb/uhc.h>

#include <zephyr/usb/usbh.h>

#include "uhc_common.h"
#include "usbh_test_common.h"
#include "usbh_vrt_test.h"
#include "usbh_xfer_test_evt.h"

static atomic_t enqueue_mode = USBH_VRT_ENQUEUE_PROCEED;
static atomic_t enqueue_err;
static sys_dlist_t held_list;

struct held_node {
	sys_dnode_t node;
	struct uhc_transfer *xfer;
};

K_MEM_SLAB_DEFINE_STATIC_TYPE(held_slab, struct held_node, CONFIG_UHC_XFER_COUNT);

void usbh_vrt_test_hooks_reset(void)
{
	struct held_node *hn;
	unsigned int key = irq_lock();

	while (!sys_dlist_is_empty(&held_list)) {
		struct uhc_transfer *xfer;

		hn = SYS_DLIST_PEEK_HEAD_CONTAINER(&held_list, hn, node);
		xfer = hn->xfer;
		sys_dlist_remove(&hn->node);
		k_mem_slab_free(&held_slab, hn);
		irq_unlock(key);

		(void)uhc_xfer_return(uhs_ctx->dev, xfer, -ECONNRESET);
		(void)uhc_xfer_unref(xfer);

		key = irq_lock();
	}

	irq_unlock(key);

	atomic_set(&enqueue_mode, USBH_VRT_ENQUEUE_PROCEED);
	atomic_set(&enqueue_err, 0);
}

void usbh_vrt_test_set_enqueue_mode(int mode)
{
	atomic_set(&enqueue_mode, mode);
}

void usbh_vrt_test_set_enqueue_err(int err)
{
	atomic_set(&enqueue_err, err);
	atomic_set(&enqueue_mode, err);
}

void usbh_vrt_test_hold_xfer(struct uhc_transfer *xfer, bool hold)
{
	struct held_node *hn;
	unsigned int key = irq_lock();

	if (!hold) {
		SYS_DLIST_FOR_EACH_CONTAINER(&held_list, hn, node) {
			if (hn->xfer == xfer) {
				sys_dlist_remove(&hn->node);
				k_mem_slab_free(&held_slab, hn);
				break;
			}
		}
		irq_unlock(key);
		return;
	}

	if (k_mem_slab_alloc(&held_slab, (void **)&hn, K_NO_WAIT) != 0) {
		irq_unlock(key);
		return;
	}

	hn->xfer = xfer;
	sys_dlist_append(&held_list, &hn->node);
	irq_unlock(key);
}

struct uhc_transfer *usbh_vrt_test_pop_held_xfer(void)
{
	struct held_node *hn;
	struct uhc_transfer *xfer;
	unsigned int key = irq_lock();

	if (sys_dlist_is_empty(&held_list)) {
		irq_unlock(key);
		return NULL;
	}

	hn = SYS_DLIST_PEEK_HEAD_CONTAINER(&held_list, hn, node);
	xfer = hn->xfer;
	sys_dlist_remove(&hn->node);
	k_mem_slab_free(&held_slab, hn);
	irq_unlock(key);

	return xfer;
}

void usbh_vrt_test_complete_xfer(const struct device *dev, struct uhc_transfer *xfer, int err)
{
	usbh_xfer_test_evt_record(EVT_TEST_COMPLETION_TRIGGER);
	usbh_vrt_test_hold_xfer(xfer, false);
	usbh_xfer_test_evt_record(EVT_UHC_RETURN);
	uhc_xfer_return(dev, xfer, err);
}

int usbh_vrt_test_ep_enqueue(const struct device *dev, struct uhc_transfer *const xfer)
{
	int mode = atomic_get(&enqueue_mode);

	if (mode < 0) {
		return mode;
	}

	if (mode == USBH_VRT_ENQUEUE_HOLD) {
		usbh_vrt_test_hold_xfer(xfer, true);
		usbh_xfer_test_evt_record(EVT_XFER_HELD);
		return USBH_VRT_ENQUEUE_HOLD;
	}

	ARG_UNUSED(dev);

	return USBH_VRT_ENQUEUE_PROCEED;
}

bool usbh_vrt_test_xfer_hold_schedule(const struct uhc_transfer *const xfer)
{
	struct held_node *hn;
	bool held = false;
	unsigned int key = irq_lock();

	SYS_DLIST_FOR_EACH_CONTAINER(&held_list, hn, node) {
		if (hn->xfer == xfer) {
			held = true;
			break;
		}
	}

	irq_unlock(key);

	return held;
}

static int vrt_hooks_init(void)
{
	sys_dlist_init(&held_list);
	return 0;
}

SYS_INIT(vrt_hooks_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
