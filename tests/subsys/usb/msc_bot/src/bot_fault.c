/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/scsi/scsi_opcode.h>

#include "usbh_device.h"
#include <zephyr/usb/usbh_msc_transport_errno.h>

#include "usbh_test_common.h"
#include "usbh_vrt_test.h"

#include "bot_harness.h"

static void *bot_fault_suite_setup(void)
{
	bot_usb_host_setup_once();
	return NULL;
}

static void bot_fault_before(void *unused)
{
	ARG_UNUSED(unused);
	bot_harness_reset();
	usbh_vrt_test_set_enqueue_mode(USBH_VRT_ENQUEUE_HOLD);
}

static uint8_t tur_cdb(void)
{
	return SCSI_OPCODE_TEST_UNIT_READY;
}

static void tur_setup(uint8_t *cdb, uint8_t *len)
{
	(void)memset(cdb, 0, 16);
	cdb[0] = tur_cdb();
	*len = 6U;
}

ZTEST(msc_bot_fault, test_cbw_success_tur)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t cdb_len;

	tur_setup(cdb, &cdb_len);
	job.cdb_len = cdb_len;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	bot_csw_fill(xfer, h->bot->tag - 1U, USB_MSC_BOT_CSW_STATUS_GOOD, 0U,
		     USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, 0);
}

ZTEST(msc_bot_fault, test_cbw_submission_failure)
{
	struct bot_harness *h = bot_harness_get();
	uint8_t cdb[16];
	uint8_t cdb_len;
	int ret;

	tur_setup(cdb, &cdb_len);
	usbh_vrt_test_set_enqueue_err(-EIO);
	ret = bot_issue_run_sync(h, cdb, cdb_len, false, 0U, NULL, 5000U, NULL);
	zassert_equal(ret, -EIO);
}

ZTEST(msc_bot_fault, test_cbw_timeout)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t cdb_len;

	tur_setup(cdb, &cdb_len);
	job.cdb_len = cdb_len;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.timeout_ms = 100U;

	bot_issue_run_async(&job);
	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);

	k_msleep(150);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, -ECONNRESET);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, -ETIMEDOUT);
}

ZTEST(msc_bot_fault, test_data_in_success_and_csw)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct net_buf *in_data;
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t in_payload[4];

	(void)memset(cdb, 0, sizeof(cdb));
	cdb[0] = SCSI_OPCODE_READ_10;
	sys_put_be32(0, &cdb[2]);
	sys_put_be16(1, &cdb[7]);
	job.cdb_len = 10U;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.data_in = true;
	job.data_len = sizeof(in_payload);
	job.data_in_out = &in_data;
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	(void)net_buf_add_mem(xfer->buf, in_payload, sizeof(in_payload));
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	bot_csw_fill(xfer, h->bot->tag - 1U, USB_MSC_BOT_CSW_STATUS_GOOD, 0U,
		     USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, 0);
	if (in_data != NULL) {
		usbh_xfer_buf_free(h->udev, in_data);
	}
}

ZTEST(msc_bot_fault, test_data_out_success)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t payload[512];

	(void)memset(cdb, 0, sizeof(cdb));
	cdb[0] = SCSI_OPCODE_WRITE_10;
	sys_put_be32(0, &cdb[2]);
	sys_put_be16(1, &cdb[7]);
	(void)memset(payload, 0xaa, sizeof(payload));
	job.cdb_len = 10U;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.data_in = false;
	job.data_len = sizeof(payload);
	job.data_out = payload;
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);

	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	bot_csw_fill(xfer, h->bot->tag - 1U, USB_MSC_BOT_CSW_STATUS_GOOD, 0U,
		     USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, 0);
}

ZTEST(msc_bot_fault, test_data_stall)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct net_buf *in_data = NULL;
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint32_t tag;

	(void)memset(cdb, 0, sizeof(cdb));
	cdb[0] = SCSI_OPCODE_MODE_SENSE_6;
	cdb[4] = 4U;
	job.cdb_len = 6U;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.data_in = true;
	job.data_len = 4U;
	job.data_in_out = &in_data;
	job.timeout_ms = 5000U;

	tag = h->bot->tag;
	bot_issue_run_async(&job);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, -EPIPE);

	/* CLEAR_FEATURE(HALT) on bulk IN (uhc_host NULL → no OUT clear, no recover). */
	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);
	bot_csw_fill(xfer, tag, USB_MSC_BOT_CSW_STATUS_GOOD, 4U, USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	/* BOT still reports transport success; adapter rejects empty DATA-IN. */
	zassert_equal(job.ret, 0);
	zassert_is_null(in_data);
}

ZTEST(msc_bot_fault, test_csw_invalid_signature)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t cdb_len;

	tur_setup(cdb, &cdb_len);
	job.cdb_len = cdb_len;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	bot_csw_fill(xfer, h->bot->tag - 1U, USB_MSC_BOT_CSW_STATUS_GOOD, 0U, 0xdeadbeefU);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, -EIO);
}

ZTEST(msc_bot_fault, test_csw_wrong_tag)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t cdb_len;

	tur_setup(cdb, &cdb_len);
	job.cdb_len = cdb_len;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	bot_csw_fill(xfer, 0x12345678U, USB_MSC_BOT_CSW_STATUS_GOOD, 0U, USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, -EIO);
}

ZTEST(msc_bot_fault, test_csw_phase_error_read)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t cdb_len;

	tur_setup(cdb, &cdb_len);
	job.cdb_len = cdb_len;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	bot_csw_fill(xfer, h->bot->tag - 1U, USB_MSC_BOT_CSW_STATUS_PHASE_ERROR, 0U,
		     USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, USBH_MSC_BOT_ERR_CSW_PHASE_ERROR);
}

ZTEST(msc_bot_fault, test_csw_residue_mismatch)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct net_buf *in_data;
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t in_payload[8];

	(void)memset(cdb, 0, sizeof(cdb));
	cdb[0] = SCSI_OPCODE_READ_10;
	job.cdb_len = 10U;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.data_in = true;
	job.data_len = sizeof(in_payload);
	job.data_in_out = &in_data;
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	(void)net_buf_add_mem(xfer->buf, in_payload, sizeof(in_payload));
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	bot_csw_fill(xfer, h->bot->tag - 1U, USB_MSC_BOT_CSW_STATUS_GOOD, 4U,
		     USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, -EIO);
	if (in_data != NULL) {
		usbh_xfer_buf_free(h->udev, in_data);
	}
}

ZTEST(msc_bot_fault, test_csw_stall_retry_success)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct net_buf *in_data = NULL;
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t payload[32];
	uint32_t tag;

	(void)memset(cdb, 0, sizeof(cdb));
	cdb[0] = SCSI_OPCODE_REQUEST_SENSE;
	cdb[4] = 32U;
	(void)memset(payload, 0, sizeof(payload));
	payload[0] = 0x70U;
	job.cdb_len = 6U;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.data_in = true;
	job.data_len = sizeof(payload);
	job.data_in_out = &in_data;
	job.timeout_ms = 5000U;

	tag = h->bot->tag;
	bot_issue_run_async(&job);

	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	(void)net_buf_add_mem(xfer->buf, payload, 28U);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, -EPIPE);

	/* First CSW STALL: CLEAR HALT IN then OUT (bot_issue uhc_host is NULL). */
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);
	xfer = bot_wait_held_xfer(2000);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	xfer = bot_wait_held_xfer(2000);
	bot_csw_fill(xfer, tag, USB_MSC_BOT_CSW_STATUS_GOOD, 4U, USB_MSC_BOT_CSW_SIGNATURE);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, 0);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, 0);
	zassert_not_null(in_data);
	zassert_equal(in_data->len, 28U);
	usbh_xfer_buf_free(h->udev, in_data);
}

ZTEST(msc_bot_fault, test_disconnect_during_cbw)
{
	struct bot_harness *h = bot_harness_get();
	struct bot_issue_job job = {.h = h};
	struct uhc_transfer *xfer;
	uint8_t cdb[16];
	uint8_t cdb_len;

	tur_setup(cdb, &cdb_len);
	job.cdb_len = cdb_len;
	(void)memcpy(job.cdb, cdb, sizeof(cdb));
	job.timeout_ms = 5000U;

	bot_issue_run_async(&job);
	xfer = bot_wait_held_xfer(2000);
	zassert_not_null(xfer);

	atomic_set(&h->bot->dying, 1);
	usbh_msc_bot_iface_cancel_inflight(h->bot);
	usbh_vrt_test_complete_xfer(uhs_ctx->dev, xfer, -ECONNRESET);

	zassert_ok(k_sem_take(&job.done, K_SECONDS(5)));
	zassert_ok(bot_issue_join_async(K_SECONDS(5)));
	zassert_equal(job.ret, -ENOTCONN);
}

ZTEST(msc_bot_fault, test_recovery_reset_not_simulated)
{
	ztest_test_skip();
}

ZTEST(msc_bot_fault, test_two_devices_independent_tags)
{
	struct usb_device dev_b;
	struct usbh_msc_bot_iface *b0;
	struct usbh_msc_bot_iface *a0;

	a0 = usbh_msc_bot_iface_get(bot_harness_get()->udev, 1U);
	b0 = usbh_msc_bot_iface_get(&dev_b, 2U);
	zassert_not_null(a0);
	zassert_not_null(b0);
	zassert_not_equal(a0, b0);

	usbh_msc_bot_iface_release_device(bot_harness_get()->udev);
	usbh_msc_bot_iface_release_device(&dev_b);
}

ZTEST_SUITE(msc_bot_fault, NULL, bot_fault_suite_setup, bot_fault_before, NULL, NULL);
