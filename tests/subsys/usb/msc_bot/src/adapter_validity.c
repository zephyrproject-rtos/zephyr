/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include <zephyr/scsi/scsi.h>
#include <zephyr/scsi/scsi_cmd.h>
#include <zephyr/scsi/scsi_opcode.h>
#include <zephyr/usb/usb_msc_scsi.h>
#include <zephyr/usb/usbh_msc_bot.h>

#include "bot_harness.h"
#include "usbh_test_common.h"
#include "usbh_vrt_test.h"

extern struct usbh_context *const uhs_ctx;

K_THREAD_STACK_DEFINE(adapter_exec_stack, 4096);
static struct k_thread adapter_exec_tcb;

struct adapter_exec_job {
	struct scsi_xfer *xfer;
	int exec_ret;
	int with_lun_ret;
	struct k_sem done;
};

static int adapter_exec_in_lun(struct scsi_device *sdev, void *ctx)
{
	struct adapter_exec_job *job = ctx;

	/* Match scsi_exec(): transport looks up the LUN via xfer->sdev. */
	job->xfer->sdev = sdev;
	job->xfer->lun = sdev->lun;
	job->exec_ret = usb_msc_scsi_api.exec(sdev->dev, job->xfer);
	return 0;
}

static void adapter_with_lun_thread(void *p1, void *p2, void *p3)
{
	struct adapter_exec_job *job = p1;
	struct bot_harness *h = bot_harness_get();

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	job->with_lun_ret =
		usb_msc_scsi_with_lun(uhs_ctx->dev, h->udev, &h->msc, 0U, adapter_exec_in_lun, job);
	k_sem_give(&job->done);
}

static void adapter_exec_run_async(struct adapter_exec_job *job)
{
	(void)k_thread_join(&adapter_exec_tcb, K_NO_WAIT);
	k_sem_init(&job->done, 0, 1);
	k_thread_create(&adapter_exec_tcb, adapter_exec_stack,
			K_THREAD_STACK_SIZEOF(adapter_exec_stack), adapter_with_lun_thread, job,
			NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
}

static int adapter_exec_join(k_timeout_t timeout)
{
	return k_thread_join(&adapter_exec_tcb, timeout);
}

static void complete_cbw_ok(void)
{
	struct uhc_transfer *xfer = bot_wait_held_xfer(2000);

	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
}

static void complete_clear_halt_ok(void)
{
	struct uhc_transfer *xfer = bot_wait_held_xfer(2000);

	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
}

static void complete_csw(uint32_t tag, uint8_t status, uint32_t residue)
{
	struct uhc_transfer *xfer = bot_wait_held_xfer(2000);

	zassert_not_null(xfer);
	bot_csw_fill(xfer, tag, status, residue, USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
}

static void *adapter_validity_suite_setup(void)
{
	bot_usb_host_setup_once();
	return NULL;
}

static void adapter_validity_before(void *unused)
{
	ARG_UNUSED(unused);
	bot_harness_reset();
	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
}

static void drive_data_in_stall_then_csw(uint32_t tag, uint32_t data_len, uint8_t csw_status)
{
	struct uhc_transfer *xfer;

	complete_cbw_ok();

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, -EPIPE);

	complete_clear_halt_ok();

	complete_csw(tag, csw_status, data_len);
}

ZTEST(msc_adapter_validity, test_data_stall_csw_good_empty_payload)
{
	struct bot_harness *h = bot_harness_get();
	struct scsi_xfer xfer = {0};
	struct adapter_exec_job job = {0};
	uint8_t buf[4];
	uint32_t tag;

	(void)memset(buf, 0xa5, sizeof(buf));
	zassert_ok(scsi_cmd_mode_sense_6_params(&xfer, buf, sizeof(buf), 0U, 0U, 0U, true));
	xfer.timeout_ms = 5000U;

	tag = h->bot->tag;
	job.xfer = &xfer;
	adapter_exec_run_async(&job);

	drive_data_in_stall_then_csw(tag, sizeof(buf), USB_MSC_BOT_CSW_STATUS_GOOD);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(adapter_exec_join(K_SECONDS(5)));
	zassert_ok(job.with_lun_ret);
	zassert_equal(job.exec_ret, -EIO);
	zassert_equal(xfer.transport_error, -EIO);
	/* Transport/data-validity failure: do not treat as successful SCSI GOOD fill. */
	zassert_equal(buf[0], 0xa5);
	zassert_equal(buf[2], 0xa5);
}

ZTEST(msc_adapter_validity, test_data_stall_csw_failed_check_condition)
{
	struct bot_harness *h = bot_harness_get();
	struct scsi_xfer xfer = {0};
	struct adapter_exec_job job = {0};
	uint8_t buf[4];
	uint32_t tag;

	(void)memset(buf, 0x5a, sizeof(buf));
	zassert_ok(scsi_cmd_mode_sense_6_params(&xfer, buf, sizeof(buf), 0U, 0U, 0U, true));
	xfer.timeout_ms = 5000U;

	tag = h->bot->tag;
	job.xfer = &xfer;
	adapter_exec_run_async(&job);

	drive_data_in_stall_then_csw(tag, sizeof(buf), USB_MSC_BOT_CSW_STATUS_FAILED);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(adapter_exec_join(K_SECONDS(5)));
	zassert_ok(job.with_lun_ret);
	zassert_equal(job.exec_ret, 0);
	zassert_equal(xfer.status, SCSI_STATUS_CHECK_CONDITION);
	zassert_equal(buf[0], 0x5a);
}

ZTEST(msc_adapter_validity, test_request_sense_short_28_of_32)
{
	struct bot_harness *h = bot_harness_get();
	struct scsi_xfer xfer = {0};
	struct adapter_exec_job job = {0};
	uint8_t sense[32];
	uint8_t wire[28];
	struct uhc_transfer *xfer_u;
	uint32_t tag;

	(void)memset(sense, 0xee, sizeof(sense));
	(void)memset(wire, 0, sizeof(wire));
	wire[0] = 0x70;
	wire[2] = 0x05;
	wire[12] = 0x20;
	wire[13] = 0x00;

	zassert_ok(scsi_cmd_request_sense(&xfer, sense, sizeof(sense)));
	xfer.timeout_ms = 5000U;

	tag = h->bot->tag;
	job.xfer = &xfer;
	adapter_exec_run_async(&job);

	complete_cbw_ok();

	xfer_u = bot_wait_held_xfer(2000);
	zassert_not_null(xfer_u);
	(void)net_buf_add_mem(xfer_u->buf, wire, sizeof(wire));
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer_u, 0);

	complete_csw(tag, USB_MSC_BOT_CSW_STATUS_GOOD, sizeof(sense) - sizeof(wire));

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(adapter_exec_join(K_SECONDS(5)));
	zassert_ok(job.with_lun_ret);
	zassert_equal(job.exec_ret, 0);
	zassert_equal(xfer.status, SCSI_STATUS_GOOD);
	zassert_equal(sense[0], 0x70);
	zassert_equal(sense[2], 0x05);
	zassert_equal(sense[12], 0x20);
}

ZTEST(msc_adapter_validity, test_read10_512_success)
{
	struct bot_harness *h = bot_harness_get();
	struct scsi_xfer xfer = {0};
	struct adapter_exec_job job = {0};
	uint8_t buf[512];
	uint8_t pattern[512];
	struct uhc_transfer *xfer_u;
	uint32_t tag;

	(void)memset(buf, 0, sizeof(buf));
	(void)memset(pattern, 0x3c, sizeof(pattern));

	zassert_ok(scsi_cmd_read_10(&xfer, 0U, 1U, buf, sizeof(buf)));
	xfer.timeout_ms = 5000U;

	tag = h->bot->tag;
	job.xfer = &xfer;
	adapter_exec_run_async(&job);

	complete_cbw_ok();

	xfer_u = bot_wait_held_xfer(2000);
	zassert_not_null(xfer_u);
	(void)net_buf_add_mem(xfer_u->buf, pattern, sizeof(pattern));
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer_u, 0);

	complete_csw(tag, USB_MSC_BOT_CSW_STATUS_GOOD, 0U);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(adapter_exec_join(K_SECONDS(5)));
	zassert_ok(job.with_lun_ret);
	zassert_equal(job.exec_ret, 0);
	zassert_equal(xfer.status, SCSI_STATUS_GOOD);
	zassert_mem_equal(buf, pattern, sizeof(buf));
}

ZTEST(msc_adapter_validity, test_read10_data_stall_csw_good_rejects)
{
	struct bot_harness *h = bot_harness_get();
	struct scsi_xfer xfer = {0};
	struct adapter_exec_job job = {0};
	uint8_t buf[512];
	uint32_t tag;

	(void)memset(buf, 0x11, sizeof(buf));
	zassert_ok(scsi_cmd_read_10(&xfer, 0U, 1U, buf, sizeof(buf)));
	xfer.timeout_ms = 5000U;

	tag = h->bot->tag;
	job.xfer = &xfer;
	adapter_exec_run_async(&job);

	drive_data_in_stall_then_csw(tag, sizeof(buf), USB_MSC_BOT_CSW_STATUS_GOOD);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(adapter_exec_join(K_SECONDS(5)));
	zassert_ok(job.with_lun_ret);
	zassert_equal(job.exec_ret, -EIO);
	zassert_equal(buf[0], 0x11);
	zassert_equal(buf[511], 0x11);
}

ZTEST_SUITE(msc_adapter_validity, NULL, adapter_validity_suite_setup, adapter_validity_before, NULL,
	    NULL);
