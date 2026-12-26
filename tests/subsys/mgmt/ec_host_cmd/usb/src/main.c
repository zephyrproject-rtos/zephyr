/*
 * Copyright (c) 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/mgmt/ec_host_cmd/backend.h>
#include <zephyr/mgmt/ec_host_cmd/ec_host_cmd.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/cbprintf.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/ztest.h>

#define EP_OUT_ADDR             0x01
#define EP_IN_BULK_ADDR         0x81
#define EP_IN_INT_ADDR          0x82
#define EP_BULK_SIZE            64U
#define CMD_TEST_ID             0x0020
#define CMD_ECHO_LAST_ID        0x0021
#define EC_HOST_REQUEST_VERSION 3
#define IRQ_TYPE_EVENT            0U
#define IRQ_TYPE_RESP_READY       1U
#define MOCK_INT_QUEUE_SIZE       4U
#define WAKEUP_WAIT_TIMEOUT_MS    100
#define NO_WAKEUP_WAIT_TIMEOUT_MS 20
#define WAKEUP_TWTRSM_ELAPSED_MS  5
#define IMMEDIATE_RESET_WAIT_US   (50 * USEC_PER_MSEC)
#define TEST_TAIL_BYTES           16U

struct test_req_payload {
	uint8_t val;
} __packed;

struct test_resp_payload {
	uint8_t val_doubled;
} __packed;

enum handler_reconfig_action {
	HANDLER_ACTION_NONE = 0,
	HANDLER_ACTION_DISABLE_AND_ENABLE,
	HANDLER_ACTION_DISABLE_ONLY,
};

static int err_log_count;
static char last_err_log_str[128];

static int test_log_str_out(int c, void *ctx)
{
	size_t *pos = ctx;

	if (*pos < sizeof(last_err_log_str) - 1) {
		last_err_log_str[(*pos)++] = (char)c;
		last_err_log_str[*pos] = '\0';
	}
	return c;
}

static void test_log_backend_process(const struct log_backend *const backend,
				     union log_msg_generic *msg)
{
	size_t pkg_len = 0;
	uint8_t *pkg;

	ARG_UNUSED(backend);
	if (log_msg_get_level(&msg->log) != LOG_LEVEL_ERR) {
		return;
	}
	err_log_count++;
	last_err_log_str[0] = '\0';
	pkg = log_msg_get_package(&msg->log, &pkg_len);
	if (pkg != NULL && pkg_len > 0) {
		size_t pos = 0;

		cbpprintf(test_log_str_out, &pos, pkg);
	}
}

static void test_log_backend_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api test_log_backend_api = {
	.process = test_log_backend_process,
	.panic = test_log_backend_panic,
};

LOG_BACKEND_DEFINE(test_log_backend, test_log_backend_api, true);

static struct usbd_context mock_uds_ctx;
static struct usbd_class_data *test_c_data;
static struct net_buf *mock_ep_out_buf;
static struct net_buf *mock_ep_in_buf;
static struct net_buf *mock_ep_int_buf;
static struct net_buf *mock_ep_int_queue[MOCK_INT_QUEUE_SIZE];
static size_t mock_ep_int_queue_len;
static int mock_ep_out_enqueue_count;
static int mock_ep_out_enqueue_err;
static int mock_ep_dequeue_err;
static int mock_ep_int_enqueue_attempts;
static int mock_ep_int_enqueue_count;
static int mock_ep_int_enqueue_err;
static bool mock_suspend_on_int_enqueue;
static int mock_wakeup_count;
static int mock_wakeup_err;
static enum handler_reconfig_action test_handler_action;
static int ep_out_count_after_mid_handler_enable;
static size_t orig_rx_len_max;
static struct k_sem handler_done_sem;
static struct k_sem wakeup_sem;

static void remove_mock_int_buf(struct net_buf *buf)
{
	for (size_t i = 0U; i < mock_ep_int_queue_len; i++) {
		if (mock_ep_int_queue[i] == buf) {
			mock_ep_int_queue_len--;
			if (i < mock_ep_int_queue_len) {
				memmove(&mock_ep_int_queue[i], &mock_ep_int_queue[i + 1U],
					(mock_ep_int_queue_len - i) *
						sizeof(mock_ep_int_queue[0]));
			}
			mock_ep_int_queue[mock_ep_int_queue_len] = NULL;
			break;
		}
	}
	mock_ep_int_buf = (mock_ep_int_queue_len > 0U) ? mock_ep_int_queue[0] : NULL;
}

static struct net_buf *pop_mock_int_buf(void)
{
	struct net_buf *buf;

	if (mock_ep_int_queue_len == 0U) {
		return NULL;
	}

	buf = mock_ep_int_queue[0];
	remove_mock_int_buf(buf);
	return buf;
}

static struct net_buf **get_ep_buf_slot(uint8_t ep)
{
	switch (ep) {
	case EP_OUT_ADDR:
		return &mock_ep_out_buf;
	case EP_IN_BULK_ADDR:
		return &mock_ep_in_buf;
	default:
		return NULL;
	}
}

int usbd_ep_enqueue(const struct usbd_class_data *const c_data, struct net_buf *const buf)
{
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct udc_buf_info *bi = udc_get_buf_info(buf);

	switch (bi->ep) {
	case EP_OUT_ADDR:
		if (mock_ep_out_enqueue_err != 0) {
			int err = mock_ep_out_enqueue_err;

			mock_ep_out_enqueue_err = 0;
			return err;
		}
		mock_ep_out_buf = buf;
		mock_ep_out_enqueue_count++;
		return 0;
	case EP_IN_BULK_ADDR:
		if (usbd_is_suspended(uds_ctx)) {
			return -EPERM;
		}
		mock_ep_in_buf = buf;
		return 0;
	case EP_IN_INT_ADDR:
		mock_ep_int_enqueue_attempts++;
		if (usbd_is_suspended(uds_ctx)) {
			return -EPERM;
		}
		if (mock_suspend_on_int_enqueue) {
			mock_suspend_on_int_enqueue = false;
			uds_ctx->status.suspended = true;
			if (mock_ep_int_enqueue_err == 0) {
				return -EPERM;
			}
		}
		if (mock_ep_int_enqueue_err != 0) {
			int err = mock_ep_int_enqueue_err;

			mock_ep_int_enqueue_err = 0;
			return err;
		}
		zassert_true(mock_ep_int_queue_len < MOCK_INT_QUEUE_SIZE,
			     "INT IN mock queue overflow");
		mock_ep_int_queue[mock_ep_int_queue_len++] = buf;
		mock_ep_int_buf = mock_ep_int_queue[0];
		mock_ep_int_enqueue_count++;
		if (sys_get_le32(buf->data) == IRQ_TYPE_RESP_READY) {
			/* EP_IN_INT_ADDR is queued last; both response buffers are ready. */
			k_sem_give(&handler_done_sem);
		}
		return 0;
	default:
		return 0;
	}
}

int usbd_ep_dequeue(struct usbd_context *uds_ctx, const uint8_t ep)
{
	struct net_buf **slot = get_ep_buf_slot(ep);

	ARG_UNUSED(uds_ctx);
	if (mock_ep_dequeue_err != 0) {
		return mock_ep_dequeue_err;
	}
	if (ep == EP_IN_INT_ADDR) {
		struct net_buf *aborted[MOCK_INT_QUEUE_SIZE];
		size_t count = mock_ep_int_queue_len;

		for (size_t i = 0U; i < count; i++) {
			aborted[i] = pop_mock_int_buf();
		}
		for (size_t i = 0U; i < count; i++) {
			test_c_data->api->request(test_c_data, aborted[i], -ECONNABORTED);
		}
		return 0;
	}
	if (slot != NULL && *slot != NULL) {
		struct net_buf *buf = *slot;

		*slot = NULL;
		test_c_data->api->request(test_c_data, buf, -ECONNABORTED);
	}
	return 0;
}

int usbd_ep_buf_free(struct usbd_context *uds_ctx, struct net_buf *buf)
{
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	struct net_buf **slot = get_ep_buf_slot(bi->ep);

	ARG_UNUSED(uds_ctx);
	if (bi->ep == EP_IN_INT_ADDR) {
		remove_mock_int_buf(buf);
	} else if (slot != NULL && *slot == buf) {
		*slot = NULL;
	}
	net_buf_unref(buf);
	return 0;
}

bool usbd_is_suspended(struct usbd_context *uds_ctx)
{
	return (uds_ctx != NULL) && (uds_ctx->status.suspended != 0U);
}

int usbd_wakeup_request(struct usbd_context *uds_ctx)
{
	mock_wakeup_count++;
	if (mock_wakeup_err != 0) {
		int err = mock_wakeup_err;

		mock_wakeup_err = 0;
		return err;
	}
	if ((uds_ctx == NULL) || (uds_ctx->status.rwup == 0U) ||
	    !usbd_is_suspended(uds_ctx)) {
		return -EACCES;
	}

	k_sem_give(&wakeup_sem);
	return 0;
}

static uint8_t calc_checksum(const uint8_t *buf, size_t len)
{
	uint8_t sum = 0;

	for (size_t i = 0; i < len; i++) {
		sum += buf[i];
	}
	return (uint8_t)(-sum);
}

static enum ec_host_cmd_status test_cmd_handler(struct ec_host_cmd_handler_args *args)
{
	const struct test_req_payload *req = args->input_buf;
	struct test_resp_payload *resp = args->output_buf;
	uint8_t captured_val = req->val;

	if (test_handler_action == HANDLER_ACTION_DISABLE_AND_ENABLE) {
		test_c_data->api->disable(test_c_data);
		test_c_data->api->enable(test_c_data);
		ep_out_count_after_mid_handler_enable = mock_ep_out_enqueue_count;
	} else if (test_handler_action == HANDLER_ACTION_DISABLE_ONLY) {
		test_c_data->api->disable(test_c_data);
		k_sem_give(&handler_done_sem);
	}

	zassert_equal(req->val, captured_val, "Request buffer mutated during handler");
	resp->val_doubled = (uint8_t)(req->val * 2U);
	args->output_buf_size = sizeof(*resp);
	return EC_HOST_CMD_SUCCESS;
}
EC_HOST_CMD_HANDLER(CMD_TEST_ID, test_cmd_handler, BIT(0), struct test_req_payload,
		    struct test_resp_payload);

static enum ec_host_cmd_status test_echo_last_handler(struct ec_host_cmd_handler_args *args)
{
	const uint8_t *input = args->input_buf;
	uint8_t *output = args->output_buf;

	output[0] = input[args->input_buf_size - 1U];
	args->output_buf_size = sizeof(*output);
	return EC_HOST_CMD_SUCCESS;
}
EC_HOST_CMD_HANDLER(CMD_ECHO_LAST_ID, test_echo_last_handler, BIT(0), uint8_t, uint8_t);

static void init_usb_host_cmd_header(struct ec_host_cmd_request_header *hdr,
				     uint8_t prtcl_ver, uint16_t cmd_id,
				     const void *payload, uint16_t payload_len)
{
	*hdr = (struct ec_host_cmd_request_header){
		.prtcl_ver = prtcl_ver,
		.cmd_id = cmd_id,
		.data_len = payload_len,
	};
	hdr->checksum = calc_checksum((const uint8_t *)hdr, sizeof(*hdr));
	if (payload != NULL && payload_len > 0) {
		hdr->checksum += calc_checksum(payload, payload_len);
	}
}

static void send_usb_out_transfer(const void *data, size_t len)
{
	struct net_buf *out_buf = mock_ep_out_buf;

	zassert_not_null(out_buf, "EP OUT must be armed before sending a transfer");
	memcpy(out_buf->data, data, len);
	out_buf->len = len;
	zassert_ok(test_c_data->api->request(test_c_data, out_buf, 0));
}

static void send_usb_host_cmd_header(uint8_t prtcl_ver, uint16_t cmd_id,
				     const void *payload, uint16_t payload_len)
{
	struct ec_host_cmd_request_header hdr;

	init_usb_host_cmd_header(&hdr, prtcl_ver, cmd_id, payload, payload_len);
	send_usb_out_transfer(&hdr, sizeof(hdr));
}

static void send_usb_host_cmd_request(uint8_t prtcl_ver, uint16_t cmd_id,
				      const void *payload, uint16_t payload_len)
{
	struct ec_host_cmd_request_header hdr;
	struct net_buf *out_buf = mock_ep_out_buf;

	zassert_not_null(out_buf, "EP OUT must be armed before sending a request");
	init_usb_host_cmd_header(&hdr, prtcl_ver, cmd_id, payload, payload_len);
	memcpy(out_buf->data, &hdr, sizeof(hdr));
	if (payload_len > 0) {
		memcpy(out_buf->data + sizeof(hdr), payload, payload_len);
	}
	out_buf->len = sizeof(hdr) + payload_len;
	zassert_ok(test_c_data->api->request(test_c_data, out_buf, 0));
}

static void complete_int_in_transfer(uint32_t expected_irq_type, int err)
{
	struct net_buf *buf = pop_mock_int_buf();

	zassert_not_null(buf, "Expected interrupt notification on INT IN endpoint");
	zassert_equal(buf->len, sizeof(uint32_t));
	zassert_equal(sys_get_le32(buf->data), expected_irq_type);
	/* Simulate UDC drivers advancing buf->data via net_buf_pull() on TX. */
	net_buf_pull(buf, buf->len);
	zassert_ok(test_c_data->api->request(test_c_data, buf, err));
}

static void complete_usb_event_int_transfer(void)
{
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_is_null(mock_ep_int_buf);
}

static void complete_usb_in_transfers(enum ec_host_cmd_status expected_result,
				      const void *expected_payload,
				      size_t expected_payload_len)
{
	const struct ec_host_cmd_response_header *resp_hdr;

	zassert_ok(k_sem_take(&handler_done_sem, K_SECONDS(1)));
	zassert_not_null(mock_ep_in_buf, "Expected response on Bulk IN endpoint");
	zassert_not_null(mock_ep_int_buf, "Expected interrupt notification on INT IN endpoint");

	resp_hdr = (const struct ec_host_cmd_response_header *)mock_ep_in_buf->data;
	zassert_equal(resp_hdr->result, expected_result);
	zassert_equal(resp_hdr->data_len, expected_payload_len);
	if (expected_payload_len > 0) {
		zassert_mem_equal(mock_ep_in_buf->data + sizeof(*resp_hdr),
				  expected_payload, expected_payload_len);
	}

	zassert_ok(test_c_data->api->request(test_c_data, mock_ep_int_buf, 0));
	zassert_ok(test_c_data->api->request(test_c_data, mock_ep_in_buf, 0));
}

static void simulate_usb_suspend(void)
{
	mock_uds_ctx.status.suspended = true;
	test_c_data->api->suspended(test_c_data);
}

static void simulate_usb_resume(void)
{
	mock_uds_ctx.status.suspended = false;
	test_c_data->api->resumed(test_c_data);
}

static void *usb_test_setup(void)
{
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();

	test_c_data = *(struct usbd_class_data **)backend->ctx;
	zassert_not_null(test_c_data);
	test_c_data->uds_ctx = &mock_uds_ctx;
	k_sem_init(&handler_done_sem, 0, 1);
	k_sem_init(&wakeup_sem, 0, 1);
	zassert_ok(ec_host_cmd_init(backend));
	orig_rx_len_max = ec_host_cmd_get_hc()->rx_ctx.len_max;
	return NULL;
}

static void usb_test_before(void *fixture)
{
	const uint8_t rx_buf_poison = 0xFFU;
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();

	ARG_UNUSED(fixture);
	hc->rx_ctx.len_max = orig_rx_len_max;
	memset(hc->rx_ctx.buf, rx_buf_poison, orig_rx_len_max);
	test_handler_action = HANDLER_ACTION_NONE;
	ep_out_count_after_mid_handler_enable = -1;
	k_sem_reset(&handler_done_sem);
	mock_uds_ctx.status.suspended = false;
	mock_uds_ctx.status.rwup = false;
	mock_ep_dequeue_err = 0;
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	usbd_ep_dequeue(NULL, EP_IN_BULK_ADDR);
	usbd_ep_dequeue(NULL, EP_IN_INT_ADDR);
	test_c_data->api->disable(test_c_data);
	k_sem_reset(&wakeup_sem);
	mock_wakeup_count = 0;
	mock_wakeup_err = 0;
	mock_ep_out_enqueue_count = 0;
	mock_ep_out_enqueue_err = 0;
	mock_ep_int_enqueue_err = 0;
	mock_suspend_on_int_enqueue = false;
	test_c_data->api->enable(test_c_data);
	/* Drain any leftover pending EVENT from a previous test. */
	while (mock_ep_int_queue_len > 0U) {
		complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	}
	mock_ep_int_enqueue_attempts = 0;
	mock_ep_int_enqueue_count = 0;
	zassert_equal(mock_ep_out_enqueue_count, 1);
	zassert_not_null(mock_ep_out_buf);
	err_log_count = 0;
	last_err_log_str[0] = '\0';
}

ZTEST(ec_host_cmd_usb, test_usb_valid_request_succeeds)
{
	const struct test_req_payload req = { .val = 0x15 };
	const struct test_resp_payload expected_resp = { .val_doubled = req.val * 2U };

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_short_header_triggers_reset)
{
	const uint8_t short_hdr[sizeof(struct ec_host_cmd_request_header) - 1] = { 0 };

	send_usb_out_transfer(short_hdr, sizeof(short_hdr));

	/* Wait for reset_work to execute and re-arm the OUT endpoint */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 2, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT");

	zassert_is_null(mock_ep_in_buf);
	zassert_not_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_exact_header_fail_truncated)
{
	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, NULL, 0);
	complete_usb_in_transfers(EC_HOST_CMD_REQUEST_TRUNCATED, NULL, 0);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
}

static void verify_invalid_protocol_version(uint8_t version)
{
	send_usb_host_cmd_header(version, CMD_TEST_ID, NULL, 0);
	complete_usb_in_transfers(EC_HOST_CMD_INVALID_HEADER, NULL, 0);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_invalid_prtcl_ver_v2_fail_invalid_header)
{
	verify_invalid_protocol_version(2);
}

ZTEST(ec_host_cmd_usb, test_usb_invalid_prtcl_ver_v4_fail_invalid_header)
{
	verify_invalid_protocol_version(4);
}

ZTEST(ec_host_cmd_usb, test_usb_invalid_prtcl_ver_max_fail_invalid_header)
{
	verify_invalid_protocol_version(UINT8_MAX);
}

ZTEST(ec_host_cmd_usb, test_usb_out_transfer_while_disabled_ignored)
{
	test_c_data->api->disable(test_c_data);
	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, NULL, 0);

	zassert_is_null(mock_ep_in_buf);
	zassert_is_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_enqueue_count, 1);
}

ZTEST(ec_host_cmd_usb, test_usb_multipart_out_request_succeeds)
{
	const struct test_req_payload req = { .val = 0x15 };
	const struct test_resp_payload expected_resp = { .val_doubled = req.val * 2U };

	/* First OUT transfer: header only (leaves backend in RECEIVING state). */
	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);

	/* Second OUT transfer: remaining payload completes the request. */
	send_usb_out_transfer(&req, sizeof(req));

	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_multipart_out_enqueue_fail_triggers_reset)
{
	const struct test_req_payload req = { .val = 0x15 };

	/* Fail the re-enqueue for the remaining payload after receiving the header. */
	mock_ep_out_enqueue_err = -EIO;
	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));

	/* Wait for reset_work to execute and re-arm the OUT endpoint. */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 2, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT");
	zassert_is_null(mock_ep_in_buf);
	zassert_not_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_enable_rx_buf_alloc_fail_disables)
{
	/* mock_ep_out_buf is already allocated; re-enabling exhausts ec_host_cmd_ep_pool. */
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 1);

	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, NULL, 0);
	zassert_is_null(mock_ep_in_buf);
	zassert_is_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_enqueue_rx_buf_fail_releases_buf)
{
	/* Undo usb_test_before(): free the RX buffer back to the pool and disable. */
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);
	mock_ep_out_enqueue_count = 0;

	/* Fail the next EP OUT enqueue once; enable() must unref the allocated buffer. */
	mock_ep_out_enqueue_err = -EIO;
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 0);
	zassert_is_null(mock_ep_out_buf);

	/* Error is cleared and buffer was returned to pool, so re-enabling succeeds. */
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 1);
	zassert_not_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_in_bulk_arm_rx_failure_triggers_reset)
{
	const struct test_req_payload req = { .val = 0x15 };
	const struct test_resp_payload expected_resp = { .val_doubled = req.val * 2U };

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	zassert_ok(k_sem_take(&handler_done_sem, K_SECONDS(1)));
	zassert_ok(test_c_data->api->request(test_c_data, mock_ep_int_buf, 0));

	mock_ep_out_enqueue_err = -EIO;
	zassert_ok(test_c_data->api->request(test_c_data, mock_ep_in_buf, 0));

	/* Wait for reset_work to execute and re-arm the OUT endpoint. */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 2, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT");
	zassert_not_null(mock_ep_out_buf);

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_reenable_during_processing_defers_ep_out_rearm)
{
	const struct test_req_payload req = { .val = 0x21 };
	const struct test_req_payload next_req = { .val = 0x10 };
	const struct test_resp_payload expected_next_resp = { .val_doubled = next_req.val * 2U };

	test_handler_action = HANDLER_ACTION_DISABLE_AND_ENABLE;

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));

	/*
	 * Because the USB class was disabled and re-enabled while req was processing,
	 * send() must drop the stale response and immediately re-arm EP OUT.
	 */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 2, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for send() to drop stale response and re-arm EP OUT");

	zassert_equal(ep_out_count_after_mid_handler_enable, 1,
		      "EP OUT must not be re-armed by enable() while command is processing");
	zassert_is_null(mock_ep_in_buf,
			"Stale response from prior command must not be sent on Bulk IN");
	zassert_is_null(mock_ep_int_buf,
			"Stale RESP_READY notification must not be sent on INT IN");
	zassert_not_null(mock_ep_out_buf, "EP OUT must be re-armed for the next command");

	test_handler_action = HANDLER_ACTION_NONE;
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &next_req,
				  sizeof(next_req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_next_resp,
				  sizeof(expected_next_resp));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_drop_response_arm_rx_failure_triggers_reset)
{
	const struct test_req_payload req = { .val = 0x21 };
	const struct test_req_payload next_req = { .val = 0x10 };
	const struct test_resp_payload expected_next_resp = { .val_doubled = next_req.val * 2U };

	test_handler_action = HANDLER_ACTION_DISABLE_AND_ENABLE;
	mock_ep_out_enqueue_err = -EIO;

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));

	/*
	 * When re-arming EP OUT fails while dropping the stale response in send(),
	 * reset_work must be scheduled to recover and re-arm EP OUT.
	 */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 2, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT after re-arm failure");
	zassert_equal(ep_out_count_after_mid_handler_enable, 1);
	zassert_is_null(mock_ep_in_buf);
	zassert_is_null(mock_ep_int_buf);
	zassert_not_null(mock_ep_out_buf);

	test_handler_action = HANDLER_ACTION_NONE;
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &next_req,
				  sizeof(next_req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_next_resp,
				  sizeof(expected_next_resp));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_disable_during_processing_then_enable_rearms)
{
	const struct test_req_payload req = { .val = 0x33 };
	const struct test_req_payload next_req = { .val = 0x07 };
	const struct test_resp_payload expected_next_resp = { .val_doubled = next_req.val * 2U };

	test_handler_action = HANDLER_ACTION_DISABLE_ONLY;

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));

	zassert_ok(k_sem_take(&handler_done_sem, K_SECONDS(1)));
	zassert_true(WAIT_FOR(ec_host_cmd_get_hc()->state == EC_HOST_CMD_STATE_RECEIVING,
			      1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for host command thread to finish send()");

	zassert_is_null(mock_ep_in_buf);
	zassert_equal(mock_ep_out_enqueue_count, 1);

	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 2,
		      "enable() after failed send must arm EP OUT (no buffer lock deadlock)");
	zassert_not_null(mock_ep_out_buf);

	test_handler_action = HANDLER_ACTION_NONE;
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &next_req,
				  sizeof(next_req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_next_resp,
				  sizeof(expected_next_resp));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_disable_during_sending_then_enable_rearms)
{
	const struct test_req_payload req = { .val = 0x44 };
	const struct test_req_payload next_req = { .val = 0x55 };
	const struct test_resp_payload expected_next_resp = { .val_doubled = next_req.val * 2U };

	test_handler_action = HANDLER_ACTION_NONE;

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	zassert_ok(k_sem_take(&handler_done_sem, K_SECONDS(1)));

	/* At this point, the handler has finished processing and called send().
	 * The state is USB_EC_HOST_CMD_STATE_SENDING. mock_ep_in_buf has the response.
	 */
	zassert_not_null(mock_ep_in_buf);
	zassert_not_null(mock_ep_int_buf);

	/* Simulate disable occurring while in SENDING state */
	test_c_data->api->disable(test_c_data);

	/* UDC driver flushes/cancels endpoints on disable */
	usbd_ep_dequeue(NULL, EP_IN_BULK_ADDR);
	usbd_ep_dequeue(NULL, EP_IN_INT_ADDR);

	zassert_equal(mock_ep_out_enqueue_count, 1, "EP OUT should not be armed while disabled");
	zassert_is_null(mock_ep_out_buf);

	/* Enable should re-arm EP OUT to accept the next command */
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 2,
		      "enable() after cancelled SENDING must re-arm EP OUT");
	zassert_not_null(mock_ep_out_buf);

	/* Next command should work normally */
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &next_req,
				  sizeof(next_req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_next_resp,
				  sizeof(expected_next_resp));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_while_active_enqueues_immediately)
{
	mock_uds_ctx.status.rwup = true;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_wakeup_count, 0);
	complete_usb_event_int_transfer();

	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 1);
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_while_disabled_defers_until_enable)
{
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);

	ec_host_cmd_backend_usb_trigger_event();
	test_c_data->api->resumed(test_c_data);

	zassert_equal(mock_ep_int_enqueue_attempts, 0);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_is_null(mock_ep_int_buf);
	zassert_equal(mock_wakeup_count, 0);

	test_c_data->api->enable(test_c_data);

	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();

	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 1);
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_while_disabled_and_suspended_skips_wakeup)
{
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);
	mock_uds_ctx.status.suspended = true;
	mock_uds_ctx.status.rwup = true;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 0);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_is_null(mock_ep_int_buf);
	zassert_equal(mock_wakeup_count, 0);

	test_c_data->api->enable(test_c_data);
	mock_uds_ctx.status.suspended = false;
	test_c_data->api->resumed(test_c_data);

	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_enable_while_suspended_defers_event_until_resume)
{
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);
	ec_host_cmd_backend_usb_trigger_event();
	mock_uds_ctx.status.suspended = true;

	test_c_data->api->enable(test_c_data);

	zassert_equal(mock_ep_int_enqueue_attempts, 0);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_is_null(mock_ep_int_buf);

	mock_uds_ctx.status.suspended = false;
	test_c_data->api->resumed(test_c_data);

	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_while_suspended_with_rwup_wakes_host)
{
	mock_uds_ctx.status.rwup = true;
	simulate_usb_suspend();
	k_msleep(WAKEUP_TWTRSM_ELAPSED_MS);

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 0);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_equal(mock_wakeup_count, 1);

	simulate_usb_resume();

	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_while_suspended_without_rwup_skips_wakeup)
{
	mock_uds_ctx.status.suspended = true;
	mock_uds_ctx.status.rwup = false;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 0);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_equal(mock_wakeup_count, 0);

	mock_uds_ctx.status.suspended = false;
	test_c_data->api->resumed(test_c_data);

	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_concurrent_suspend_on_enqueue_wakes_host)
{
	mock_uds_ctx.status.rwup = true;
	mock_suspend_on_int_enqueue = true;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_is_null(mock_ep_int_buf);
	/* Suspend just occurred (no suspend timestamp yet), so wakeup defers for TWTRSM. */
	zassert_equal(mock_wakeup_count, 0);
	zassert_ok(k_sem_take(&wakeup_sem, K_MSEC(WAKEUP_WAIT_TIMEOUT_MS)));
	zassert_equal(mock_wakeup_count, 1);

	simulate_usb_resume();

	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_eperm_when_not_suspended_skips_wakeup)
{
	mock_uds_ctx.status.rwup = true;
	mock_ep_int_enqueue_err = -EPERM;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_is_null(mock_ep_int_buf);
	zassert_equal(mock_wakeup_count, 0);

	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_non_eperm_error_skips_wakeup)
{
	mock_uds_ctx.status.rwup = true;
	mock_ep_int_enqueue_err = -EIO;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_is_null(mock_ep_int_buf);
	zassert_equal(mock_wakeup_count, 0);

	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

static void verify_signal_event_enqueue_err_log(int err, bool concurrent_suspend,
						bool expect_err_log)
{
	mock_suspend_on_int_enqueue = concurrent_suspend;
	mock_ep_int_enqueue_err = err;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_ep_int_enqueue_attempts, 1);
	zassert_equal(mock_ep_int_enqueue_count, 0);
	if (expect_err_log) {
		char expected[64];

		snprintk(expected, sizeof(expected), "Failed to enqueue EP IN INT: %d", err);
		zassert_equal(err_log_count, 1);
		zassert_str_equal(last_err_log_str, expected);
	} else {
		zassert_equal(err_log_count, 0);
	}

	mock_uds_ctx.status.suspended = false;
	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_signal_event_concurrent_suspend_suppresses_error_log)
{
	verify_signal_event_enqueue_err_log(0, true, false);
}

ZTEST(ec_host_cmd_usb, test_usb_signal_event_non_suspend_eperm_logs_error)
{
	verify_signal_event_enqueue_err_log(-EPERM, false, true);
}

ZTEST(ec_host_cmd_usb, test_usb_signal_event_non_eperm_error_logs_error)
{
	verify_signal_event_enqueue_err_log(-EIO, false, true);
}

ZTEST(ec_host_cmd_usb, test_usb_signal_event_concurrent_suspend_non_eperm_logs_error)
{
	verify_signal_event_enqueue_err_log(-EIO, true, true);
}

ZTEST(ec_host_cmd_usb, test_usb_multiple_events_do_not_exhaust_int_pool)
{
	const struct test_req_payload req = { .val = 0x15 };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2a };
	const struct ec_host_cmd_response_header *resp_hdr;

	for (size_t i = 0U; i < MOCK_INT_QUEUE_SIZE + 2U; i++) {
		ec_host_cmd_backend_usb_trigger_event();
	}
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	/* Host command RESP_READY must still allocate and enqueue without failing. */
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	zassert_ok(k_sem_take(&handler_done_sem, K_SECONDS(1)));
	zassert_equal(mock_ep_int_enqueue_count, 2);
	zassert_equal(mock_ep_int_queue_len, 2U);

	resp_hdr = (const struct ec_host_cmd_response_header *)mock_ep_in_buf->data;
	zassert_equal(resp_hdr->result, EC_HOST_CMD_SUCCESS);
	zassert_equal(resp_hdr->data_len, sizeof(expected_resp));
	zassert_mem_equal(mock_ep_in_buf->data + sizeof(*resp_hdr),
			  &expected_resp, sizeof(expected_resp));

	/*
	 * Completing the first EVENT re-enqueues one coalesced EVENT for the
	 * triggers that arrived while it was in flight.
	 */
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_enqueue_count, 3);
	zassert_equal(mock_ep_int_queue_len, 2U);

	complete_int_in_transfer(IRQ_TYPE_RESP_READY, 0);
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_ok(test_c_data->api->request(test_c_data, mock_ep_in_buf, 0));
	zassert_equal(mock_ep_int_queue_len, 0U);

	/* Subsequent event reuses the pre-allocated buffer cleanly. */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 4);
	zassert_equal(mock_ep_int_queue_len, 1U);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);

	/* Completed event must leave EVENT_PENDING cleared on resume. */
	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 4);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_event_enqueue_failure_retains_pending_on_resume)
{
	mock_ep_int_enqueue_err = -EAGAIN;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);

	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_event_delayed_abort_blocks_double_enqueue)
{
	const uint8_t stale_ep_addr = EP_IN_INT_ADDR + 1U;
	struct net_buf *aborted_buf;

	ec_host_cmd_backend_usb_trigger_event();
	aborted_buf = pop_mock_int_buf();
	zassert_not_null(aborted_buf);

	/*
	 * Simulate async dequeue during reconfiguration where the old EVENT
	 * buffer still carries a previous endpoint address while waiting for
	 * -ECONNABORTED across disable(), a new trigger, and enable().
	 */
	udc_get_buf_info(aborted_buf)->ep = stale_ep_addr;
	test_c_data->api->disable(test_c_data);
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	ec_host_cmd_backend_usb_trigger_event();
	test_c_data->api->enable(test_c_data);

	/* Must not double-enqueue or mutate the in-flight buffer's metadata. */
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 0U);
	zassert_equal(udc_get_buf_info(aborted_buf)->ep, stale_ep_addr);

	/*
	 * Delivering the delayed -ECONNABORTED releases the buffer, refreshes
	 * its endpoint address under exclusive ownership, and signals the
	 * pending event.
	 */
	zassert_ok(test_c_data->api->request(test_c_data, aborted_buf, -ECONNABORTED));
	zassert_equal(mock_ep_int_enqueue_count, 2);
	zassert_equal(mock_ep_int_queue_len, 1U);
	zassert_equal(udc_get_buf_info(mock_ep_int_buf)->ep, EP_IN_INT_ADDR);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_unpolled_event_aborted_on_disable_reenqueues_on_enable)
{
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	/*
	 * Even if no new trigger arrives, an unpolled EVENT aborted during
	 * disable/dequeue must be preserved and re-enqueued on enable().
	 */
	test_c_data->api->disable(test_c_data);
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	usbd_ep_dequeue(NULL, EP_IN_INT_ADDR);
	zassert_equal(mock_ep_int_queue_len, 0U);

	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 2);
	zassert_equal(mock_ep_int_queue_len, 1U);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_event_transfer_error_skips_immediate_retry)
{
	ec_host_cmd_backend_usb_trigger_event();
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	/* Non-abort transfer error clears in-flight state without immediate retry. */
	complete_int_in_transfer(IRQ_TYPE_EVENT, -EIO);
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 0U);

	/* Coalesced pending event is flushed on subsequent resume. */
	test_c_data->api->resumed(test_c_data);
	zassert_equal(mock_ep_int_enqueue_count, 2);
	zassert_equal(mock_ep_int_queue_len, 1U);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_with_enqueued_event_triggers_wakeup)
{
	mock_uds_ctx.status.rwup = true;

	/* Trigger an event and leave it unpolled on INT IN when the host suspends. */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();
	/* Remote wakeup must be deferred rather than called inside suspended(). */
	zassert_equal(mock_wakeup_count, 0);

	zassert_ok(k_sem_take(&wakeup_sem, K_MSEC(WAKEUP_WAIT_TIMEOUT_MS)));
	zassert_equal(mock_wakeup_count, 1);

	/* Resuming leaves the already-enqueued EVENT in place without double-enqueueing. */
	simulate_usb_resume();
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_with_pending_event_triggers_wakeup)
{
	mock_uds_ctx.status.rwup = true;

	/* Leave EVENT_PENDING set without an enqueued buffer, then suspend. */
	mock_ep_int_enqueue_err = -EAGAIN;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);

	simulate_usb_suspend();
	zassert_equal(mock_wakeup_count, 0);

	zassert_ok(k_sem_take(&wakeup_sem, K_MSEC(WAKEUP_WAIT_TIMEOUT_MS)));
	zassert_equal(mock_wakeup_count, 1);

	simulate_usb_resume();
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);

	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_without_event_does_not_wake)
{
	mock_uds_ctx.status.rwup = true;
	simulate_usb_suspend();
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);
	simulate_usb_resume();
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_while_disabled_does_not_wake)
{
	test_c_data->api->disable(test_c_data);
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	mock_uds_ctx.status.rwup = true;

	/* Sets EVENT_PENDING while disabled (-EACCES). */
	ec_host_cmd_backend_usb_trigger_event();
	simulate_usb_suspend();

	/*
	 * Re-enable while still suspended so should_wake_host() becomes true;
	 * only the guard in suspended() prevents wakeup_work from having been
	 * scheduled.
	 */
	test_c_data->api->enable(test_c_data);

	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_without_rwup_does_not_wake)
{
	mock_uds_ctx.status.rwup = false;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();

	/*
	 * Enable rwup while still suspended so should_wake_host() becomes true;
	 * only the guard in suspended() prevents wakeup_work from having been
	 * scheduled.
	 */
	mock_uds_ctx.status.rwup = true;

	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_wakeup_cancelled_on_resume)
{
	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();
	simulate_usb_resume();

	/*
	 * Re-mark the bus suspended without calling suspended() so
	 * should_wake_host() is true again while the event transfer is still
	 * in flight; only k_work_cancel_delayable() in resumed() prevents the
	 * previously scheduled wakeup_work from firing.
	 */
	mock_uds_ctx.status.suspended = true;

	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	mock_uds_ctx.status.suspended = false;
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_wakeup_cancelled_on_disable)
{
	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();
	test_c_data->api->disable(test_c_data);
	/*
	 * Re-enable while still suspended so should_wake_host() is true again;
	 * only k_work_cancel_delayable() in disable() prevents the previously
	 * scheduled wakeup_work from firing.
	 */
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->enable(test_c_data);

	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	usbd_ep_dequeue(NULL, EP_IN_INT_ADDR);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_wakeup_skips_when_event_completed)
{
	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();
	/*
	 * If the event completes before wakeup_work runs (clearing both
	 * EVENT_ENQUEUED and EVENT_PENDING), wakeup_work must re-check
	 * should_wake_host() and skip calling usbd_wakeup_request().
	 */
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);

	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);
}

ZTEST(ec_host_cmd_usb, test_usb_suspend_wakeup_work_skips_when_bus_no_longer_suspended)
{
	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();
	/*
	 * Simulate UDC clearing suspended status before wakeup_work runs (and
	 * before resumed() cancels it): wakeup_work must re-check
	 * should_wake_host() and skip calling usbd_wakeup_request().
	 */
	mock_uds_ctx.status.suspended = false;

	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_within_twtrsm_keeps_pending_wakeup)
{
	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	simulate_usb_suspend();
	zassert_equal(mock_wakeup_count, 0);

	/*
	 * Triggering a new event before REMOTE_WAKEUP_DELAY_MS has elapsed must
	 * not cancel the pending wakeup_work to wake early (which would violate
	 * USB 2.0 TWTRSM); it lets the single deferred wakeup fire on time.
	 */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_wakeup_count, 0);

	zassert_ok(k_sem_take(&wakeup_sem, K_MSEC(WAKEUP_WAIT_TIMEOUT_MS)));
	zassert_equal(mock_wakeup_count, 1);
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 1);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_shortly_after_suspend_defers_wakeup)
{
	mock_uds_ctx.status.rwup = true;
	simulate_usb_suspend();
	zassert_equal(mock_wakeup_count, 0);

	/*
	 * No event was pending at suspend (so suspended() did not schedule
	 * wakeup_work), but triggering an event within REMOTE_WAKEUP_DELAY_MS
	 * still defers wakeup to satisfy TWTRSM.
	 */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_wakeup_count, 0);

	zassert_ok(k_sem_take(&wakeup_sem, K_MSEC(WAKEUP_WAIT_TIMEOUT_MS)));
	zassert_equal(mock_wakeup_count, 1);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_trigger_event_after_twtrsm_wakes_synchronously)
{
	mock_uds_ctx.status.rwup = true;
	simulate_usb_suspend();
	k_msleep(WAKEUP_TWTRSM_ELAPSED_MS);

	/* Once REMOTE_WAKEUP_DELAY_MS has elapsed, trigger_event() wakes synchronously. */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_wakeup_count, 1);
	zassert_ok(k_sem_take(&wakeup_sem, K_NO_WAIT));

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_wakeup_eacces_suppresses_error_log)
{
	mock_uds_ctx.status.rwup = true;
	simulate_usb_suspend();
	k_msleep(WAKEUP_TWTRSM_ELAPSED_MS);
	mock_wakeup_err = -EACCES;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_wakeup_count, 1);
	zassert_equal(k_sem_count_get(&wakeup_sem), 0U);
	zassert_equal(err_log_count, 0);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_wakeup_non_eacces_error_logs_error)
{
	char expected[64];

	snprintk(expected, sizeof(expected), "Failed to wake-up host: %d", -EIO);
	mock_uds_ctx.status.rwup = true;
	simulate_usb_suspend();
	k_msleep(WAKEUP_TWTRSM_ELAPSED_MS);
	mock_wakeup_err = -EIO;

	ec_host_cmd_backend_usb_trigger_event();

	zassert_equal(mock_wakeup_count, 1);
	zassert_equal(k_sem_count_get(&wakeup_sem), 0U);
	zassert_equal(err_log_count, 1);
	zassert_str_equal(last_err_log_str, expected);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_reset_dequeue_err_cancels_wakeup)
{
	const uint8_t short_hdr[sizeof(struct ec_host_cmd_request_header) - 1] = { 0 };

	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	/*
	 * Arm reset_work (K_NO_WAIT) and wakeup_work (3 ms) under sched_lock so
	 * reset_work runs first while wakeup_work is pending, then inject a
	 * dequeue failure so reset_work aborts with state left DISABLED.
	 */
	mock_ep_dequeue_err = -EIO;
	k_sched_lock();
	send_usb_out_transfer(short_hdr, sizeof(short_hdr));
	simulate_usb_suspend();
	k_sched_unlock();

	zassert_true(WAIT_FOR(err_log_count > 0, 100 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for reset_work dequeue error");
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	/*
	 * With EC_HOST_CMD_CLASS_ENABLED cleared on dequeue failure, triggering
	 * a new event while suspended, resuming, or suspending again must not
	 * wake the host or enqueue events until the class is re-enabled.
	 */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	mock_ep_dequeue_err = 0;
	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);

	simulate_usb_suspend();
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	simulate_usb_resume();
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_int_queue_len, 1U);
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_enable_arm_rx_fail_clears_class_enabled)
{
	/* Free the RX buffer back to the pool and disable the class first. */
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);
	mock_uds_ctx.status.rwup = true;

	/* Inject an EP OUT enqueue failure during enable(). */
	mock_ep_out_enqueue_err = -EIO;
	test_c_data->api->enable(test_c_data);
	zassert_is_null(mock_ep_out_buf);

	/*
	 * With EC_HOST_CMD_CLASS_ENABLED cleared on arm_rx() failure, active
	 * event triggers, suspend, suspended event triggers, and resume must
	 * not enqueue events or wake the host until enable() succeeds.
	 */
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 0U);

	simulate_usb_suspend();
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(k_sem_take(&wakeup_sem, K_MSEC(NO_WAKEUP_WAIT_TIMEOUT_MS)), -EAGAIN);
	zassert_equal(mock_wakeup_count, 0);

	simulate_usb_resume();
	zassert_equal(mock_ep_int_queue_len, 0U);

	test_c_data->api->enable(test_c_data);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_int_queue_len, 1U);
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_init_rejects_null_buffers)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */
	uint8_t rx_buf[EP_BULK_SIZE];
	uint8_t tx_buf[sizeof(struct ec_host_cmd_response_header)];
	struct ec_host_cmd_rx_ctx valid_rx = {
		.buf = rx_buf,
		.len_max = sizeof(rx_buf),
	};
	struct ec_host_cmd_tx_buf valid_tx = {
		.buf = tx_buf,
		.len_max = sizeof(tx_buf),
	};
	struct ec_host_cmd_rx_ctx null_rx_buf = {
		.buf = NULL,
		.len_max = sizeof(rx_buf),
	};
	struct ec_host_cmd_tx_buf null_tx_buf = {
		.buf = NULL,
		.len_max = sizeof(tx_buf),
	};

	zassert_equal(backend->api->init(backend, NULL, &valid_tx), -EINVAL);
	zassert_equal(backend->api->init(backend, &valid_rx, NULL), -EINVAL);
	zassert_equal(backend->api->init(backend, &null_rx_buf, &valid_tx), -EINVAL);
	zassert_equal(backend->api->init(backend, &valid_rx, &null_tx_buf), -EINVAL);

	/* Failed init must not overwrite active backend state or buffer pointers. */
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_in_buf->len,
		      sizeof(struct ec_host_cmd_response_header) + sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->data, ec_host_cmd_get_hc()->rx_ctx.buf);
}

struct test_alt_buffers {
	uint8_t rx_buf[EP_BULK_SIZE] __aligned(UDC_BUF_ALIGN);
	uint8_t tx_buf[sizeof(struct ec_host_cmd_response_header)] __aligned(UDC_BUF_ALIGN);
	struct ec_host_cmd_rx_ctx rx;
	struct ec_host_cmd_tx_buf tx;
};

static void init_alt_buffers(struct test_alt_buffers *alt)
{
	memset(alt, 0, sizeof(*alt));
	alt->rx.buf = alt->rx_buf;
	alt->rx.len_max = sizeof(alt->rx_buf);
	alt->tx.buf = alt->tx_buf;
	alt->tx.len_max = sizeof(alt->tx_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_init_alloc_fail_preserves_state)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */
	struct test_alt_buffers alt;

	init_alt_buffers(&alt);

	/* Both ec_host_cmd_ep_pool slots are busy (usb_tx_buf + armed EP OUT). */
	zassert_equal(backend->api->init(backend, &alt.rx, &alt.tx), -ENOMEM);

	/* -ENOMEM must preserve active backend state and buffer pointers. */
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_in_buf->len,
		      sizeof(struct ec_host_cmd_response_header) + sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->data, ec_host_cmd_get_hc()->rx_ctx.buf);
}

ZTEST(ec_host_cmd_usb, test_usb_init_alloc_fail_during_receiving_preserves_reset_work)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	struct test_alt_buffers alt;

	init_alt_buffers(&alt);

	/* Start a multipart OUT transfer so reset_work is pending and both pool slots are busy. */
	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	zassert_equal(mock_ep_out_enqueue_count, 2);

	zassert_equal(backend->api->init(backend, &alt.rx, &alt.tx), -ENOMEM);

	/* The pending OUT_TRANSFER_TIMEOUT_MS reset_work must still fire and re-arm EP OUT. */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 3, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT");
	zassert_is_null(mock_ep_in_buf);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->data, ec_host_cmd_get_hc()->rx_ctx.buf);
}

ZTEST(ec_host_cmd_usb, test_usb_init_alloc_fail_during_suspend_preserves_wakeup_work)
{
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	struct test_alt_buffers alt;

	init_alt_buffers(&alt);
	mock_uds_ctx.status.rwup = true;
	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_queue_len, 1U);

	/* Suspend schedules wakeup_work while both ec_host_cmd_ep_pool slots remain busy. */
	simulate_usb_suspend();
	zassert_equal(mock_wakeup_count, 0);

	zassert_equal(backend->api->init(backend, &alt.rx, &alt.tx), -ENOMEM);

	/* The pending wakeup_work must still fire. */
	zassert_ok(k_sem_take(&wakeup_sem, K_MSEC(WAKEUP_WAIT_TIMEOUT_MS)));
	zassert_equal(mock_wakeup_count, 1);

	simulate_usb_resume();
	complete_int_in_transfer(IRQ_TYPE_EVENT, 0);
	zassert_equal(mock_ep_int_queue_len, 0U);
}

ZTEST(ec_host_cmd_usb, test_usb_init_reinit_releases_previous_tx_buf)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */

	/* Release the armed EP OUT buffer so ec_host_cmd_ep_pool has a free slot. */
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);

	/* Repeated re-init must unref the prior usb_tx_buf rather than exhaust the pool. */
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));

	mock_ep_out_enqueue_count = 0;
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 1);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf);

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_in_buf->len,
		      sizeof(struct ec_host_cmd_response_header) + sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 2);
}

ZTEST(ec_host_cmd_usb, test_usb_init_reinit_reuses_event_buf_without_exhausting_int_pool)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */

	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);

	/*
	 * int_ep_pool holds 4 entries (1 allocated in setup). Re-initializing
	 * 4 times exhausts int_ep_pool (-ENOMEM) if init() allocates a new
	 * event buffer instead of reusing ctx->usb_int_event_buf.
	 */
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));

	test_c_data->api->enable(test_c_data);

	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 1);
	zassert_equal(mock_ep_int_queue_len, 1U);
	complete_usb_event_int_transfer();

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
}

ZTEST(ec_host_cmd_usb, test_usb_init_reinit_preserves_in_flight_event_buf)
{
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	struct net_buf *in_flight_buf;

	/* Leave an EVENT transfer in flight on INT IN across disable() and re-init. */
	ec_host_cmd_backend_usb_trigger_event();
	in_flight_buf = mock_ep_int_buf;
	zassert_not_null(in_flight_buf);

	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);
	zassert_ok(backend->api->init(backend, &hc->rx_ctx, &hc->tx));
	test_c_data->api->enable(test_c_data);

	/*
	 * Completing the in-flight transfer must still match ctx->usb_int_event_buf
	 * in ec_host_cmd_request() so EC_HOST_CMD_EVENT_ENQUEUED is cleared and
	 * subsequent events can be signaled.
	 */
	complete_usb_event_int_transfer();

	ec_host_cmd_backend_usb_trigger_event();
	zassert_equal(mock_ep_int_enqueue_count, 2);
	zassert_equal(mock_ep_int_queue_len, 1U);
	zassert_equal(mock_ep_int_buf, in_flight_buf);

	complete_usb_event_int_transfer();
}

ZTEST(ec_host_cmd_usb, test_usb_init_rejects_small_rx_buffer)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */
	struct test_alt_buffers alt;

	init_alt_buffers(&alt);

	alt.rx.len_max = EP_BULK_SIZE - 1U;
	zassert_equal(backend->api->init(backend, &alt.rx, &alt.tx), -EINVAL);
	alt.rx.len_max = 0;
	zassert_equal(backend->api->init(backend, &alt.rx, &alt.tx), -EINVAL);

	/* Failed init must not overwrite active backend state or buffer pointers. */
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_in_buf->len,
		      sizeof(struct ec_host_cmd_response_header) + sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->data, ec_host_cmd_get_hc()->rx_ctx.buf);
}

ZTEST(ec_host_cmd_usb, test_usb_init_accepts_exact_min_rx_buffer)
{
	struct ec_host_cmd_backend *backend = ec_host_cmd_backend_get_usb();
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	const size_t orig_len_max = hc->rx_ctx.len_max;
	int ret;

	/* Release the armed EP OUT buffer so ec_host_cmd_ep_pool has a free slot. */
	usbd_ep_dequeue(NULL, EP_OUT_ADDR);
	test_c_data->api->disable(test_c_data);

	hc->rx_ctx.len_max = EP_BULK_SIZE;
	ret = backend->api->init(backend, &hc->rx_ctx, &hc->tx);
	hc->rx_ctx.len_max = orig_len_max;
	zassert_ok(ret);

	mock_ep_out_enqueue_count = 0;
	test_c_data->api->enable(test_c_data);
	zassert_equal(mock_ep_out_enqueue_count, 1);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf);
}

ZTEST(ec_host_cmd_usb, test_usb_out_transfer_overflow_triggers_reset)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */
	const uint16_t payload_len = (uint16_t)(hc->rx_ctx.len_max -
						sizeof(struct ec_host_cmd_request_header));
	struct net_buf *out_buf;

	/* First OUT transfer: header expecting a full-buffer payload. */
	send_usb_host_cmd_header(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, NULL, payload_len);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);

	/* Simulate a UDC reporting a completion length 1 byte past len_max. */
	out_buf = mock_ep_out_buf;
	out_buf->len = payload_len + 1U;
	zassert_ok(test_c_data->api->request(test_c_data, out_buf, 0));

	/*
	 * Wait less than OUT_TRANSFER_TIMEOUT_MS (100 ms) so this verifies
	 * immediate k_work_reschedule(..., K_NO_WAIT) rather than timeout expiry.
	 */
	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 3, IMMEDIATE_RESET_WAIT_US, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT");
	zassert_is_null(mock_ep_in_buf);
	zassert_equal(hc->rx_ctx.len, sizeof(struct ec_host_cmd_request_header));
	zassert_not_null(mock_ep_out_buf);

	/* Backend recovers and serves subsequent requests normally. */
	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &req, sizeof(req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 4);
}

ZTEST(ec_host_cmd_usb, test_usb_first_out_transfer_overflow_triggers_reset)
{
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	struct net_buf *out_buf = mock_ep_out_buf;

	/* Simulate a UDC reporting a first-transfer completion 1 byte past len_max. */
	out_buf->len = (uint16_t)(hc->rx_ctx.len_max + 1U);
	zassert_ok(test_c_data->api->request(test_c_data, out_buf, 0));

	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 2, IMMEDIATE_RESET_WAIT_US, k_msleep(1)),
		     "Timeout waiting for reset_work to re-arm EP OUT");
	zassert_is_null(mock_ep_in_buf);
	zassert_equal(hc->rx_ctx.len, 0);
	zassert_not_null(mock_ep_out_buf);
}

ZTEST(ec_host_cmd_usb, test_usb_out_transfer_exact_max_len_succeeds)
{
	enum {
		ARBITRARY_REQ_VAL = 0x15U,
	};
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	const struct test_req_payload req = { .val = ARBITRARY_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x2aU }; /* 0x15 * 2 */
	const uint8_t tail_byte = 0x5AU;
	const uint16_t payload_len = (uint16_t)(hc->rx_ctx.len_max -
						sizeof(struct ec_host_cmd_request_header));
	const uint16_t remaining = (uint16_t)(hc->rx_ctx.len_max - EP_BULK_SIZE);
	struct ec_host_cmd_request_header hdr;
	uint8_t first_pkt[EP_BULK_SIZE] = { 0 };
	struct net_buf *out_buf;

	/* Header checksum accounts for req at payload start and tail_byte at payload end. */
	init_usb_host_cmd_header(&hdr, EC_HOST_REQUEST_VERSION, CMD_TEST_ID, NULL, payload_len);
	hdr.checksum += calc_checksum((const uint8_t *)&req, sizeof(req));
	hdr.checksum += calc_checksum(&tail_byte, sizeof(tail_byte));
	memcpy(first_pkt, &hdr, sizeof(hdr));
	memcpy(first_pkt + sizeof(hdr), &req, sizeof(req));
	send_usb_out_transfer(first_pkt, sizeof(first_pkt));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);

	out_buf = mock_ep_out_buf;
	zassert_equal(out_buf->size, remaining);
	memset(out_buf->data, 0, remaining);
	out_buf->data[remaining - 1U] = tail_byte;
	out_buf->len = remaining;
	zassert_ok(test_c_data->api->request(test_c_data, out_buf, 0));

	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(hc->rx_ctx.len, hc->rx_ctx.len_max);
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

static void fill_test_request(uint8_t *req_buf, uint16_t cmd_id, size_t total_len)
{
	struct ec_host_cmd_request_header hdr;
	uint8_t *payload = req_buf + sizeof(hdr);
	uint16_t payload_len;

	zassert_true(total_len >= sizeof(hdr));
	zassert_true((total_len - sizeof(hdr)) <= UINT16_MAX);
	payload_len = (uint16_t)(total_len - sizeof(hdr));

	for (uint16_t i = 0U; i < payload_len; i++) {
		payload[i] = (uint8_t)(i + 1U);
	}
	init_usb_host_cmd_header(&hdr, EC_HOST_REQUEST_VERSION, cmd_id, payload, payload_len);
	memcpy(req_buf, &hdr, sizeof(hdr));
}

ZTEST(ec_host_cmd_usb, test_usb_multipart_out_enqueues_mps_aligned_size)
{
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	uint8_t req_buf[EP_BULK_SIZE + TEST_TAIL_BYTES];
	uint8_t expected_last;

	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	send_usb_out_transfer(req_buf, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE,
		      "Continuation OUT buffer must be rounded up to EP_BULK_SIZE");
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE,
		      "Continuation OUT transfer with sufficient tailroom should use direct DMA");

	send_usb_out_transfer(req_buf + EP_BULK_SIZE, TEST_TAIL_BYTES);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_multipart_out_rounds_up_multi_packet_remaining)
{
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	uint8_t req_buf[(2U * EP_BULK_SIZE) + TEST_TAIL_BYTES];
	uint8_t expected_last;

	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	/* Remaining is EP_BULK_SIZE + TEST_TAIL_BYTES; ROUND_UP scales to 2 * EP_BULK_SIZE. */
	send_usb_out_transfer(req_buf, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, 2U * EP_BULK_SIZE,
		      "Multi-packet remaining length should round up to 2 * EP_BULK_SIZE");
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE);

	send_usb_out_transfer(req_buf + EP_BULK_SIZE, EP_BULK_SIZE + TEST_TAIL_BYTES);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_exact_mps_tailroom_uses_direct_dma)
{
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	uint8_t req_buf[2U * EP_BULK_SIZE];
	uint8_t expected_last;

	hc->rx_ctx.len_max = sizeof(req_buf);
	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	send_usb_out_transfer(req_buf, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE,
		      "Exact EP_BULK_SIZE tailroom should use direct DMA");

	send_usb_out_transfer(req_buf + EP_BULK_SIZE, EP_BULK_SIZE);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_large_rx_buffer_caps_direct_dma_to_uint16_max)
{
	enum {
		MAX_U16_MPS_SIZE = 65472U, /* 1023 * 64 <= UINT16_MAX */
	};
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	struct ec_host_cmd_request_header hdr;
	uint8_t first_pkt[EP_BULK_SIZE] = { 0 };

	/*
	 * Simulate a >64 KiB RX buffer with a maximum-length request so
	 * ROUND_UP(remaining, EP_BULK_SIZE) equals 65536 (UINT16_MAX + 1).
	 * Direct DMA must be capped to 65472 rather than truncating net_buf::size to 0.
	 */
	hc->rx_ctx.len_max = (size_t)UINT16_MAX + 1U + EP_BULK_SIZE;
	init_usb_host_cmd_header(&hdr, EC_HOST_REQUEST_VERSION, CMD_TEST_ID,
				 NULL, UINT16_MAX);
	memcpy(first_pkt, &hdr, sizeof(hdr));

	send_usb_out_transfer(first_pkt, sizeof(first_pkt));
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, MAX_U16_MPS_SIZE,
		      "Direct continuation must cap to largest uint16_t MPS multiple");
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE);
}

ZTEST(ec_host_cmd_usb, test_usb_non_mps_rx_buffer_tail_uses_bounce_and_succeeds)
{
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	uint8_t req_buf[EP_BULK_SIZE + (EP_BULK_SIZE - 1U)];
	uint8_t expected_last;

	hc->rx_ctx.len_max = sizeof(req_buf);
	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	send_usb_out_transfer(req_buf, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE,
		      "Tail OUT buffer must still be full EP_BULK_SIZE");
	zassert_not_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE,
			  "Sub-MPS tailroom must use bounce buffer");

	send_usb_out_transfer(req_buf + EP_BULK_SIZE, sizeof(req_buf) - EP_BULK_SIZE);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_non_mps_rx_buffer_tail_babble_rejected_without_oob)
{
	enum {
		ARBITRARY_NEXT_REQ_VAL = 0x22U,
	};
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	const uint8_t sentinel_pattern = 0x5AU;
	const uint8_t babble_pattern = 0xAAU;
	const struct test_req_payload next_req = { .val = ARBITRARY_NEXT_REQ_VAL };
	const struct test_resp_payload expected_resp = { .val_doubled = 0x44U }; /* 0x22 * 2 */
	uint8_t req_buf[EP_BULK_SIZE + (EP_BULK_SIZE - 1U)];
	uint8_t babble[EP_BULK_SIZE];
	uint8_t sentinel[EP_BULK_SIZE];

	memset(sentinel, sentinel_pattern, sizeof(sentinel));
	memset(babble, babble_pattern, sizeof(babble));
	memcpy(hc->rx_ctx.buf + sizeof(req_buf), sentinel, sizeof(sentinel));
	hc->rx_ctx.len_max = sizeof(req_buf);

	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));

	send_usb_out_transfer(req_buf, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE);
	zassert_not_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE);

	/*
	 * Send a full EP_BULK_SIZE babble packet into the (EP_BULK_SIZE - 1) RX tail:
	 * buf->len == buf->size, and buf->len == (len_max - len) + 1U.
	 */
	send_usb_out_transfer(babble, sizeof(babble));

	zassert_true(WAIT_FOR(mock_ep_out_enqueue_count == 3, IMMEDIATE_RESET_WAIT_US, k_msleep(1)),
		     "Timeout waiting for reset_work after babble overflow");
	zassert_is_null(mock_ep_in_buf);
	zassert_equal(hc->rx_ctx.len, EP_BULK_SIZE);
	zassert_mem_equal(hc->rx_ctx.buf + sizeof(req_buf), sentinel, sizeof(sentinel),
			  "Babble packet must not overwrite past rx_ctx.len_max");

	send_usb_host_cmd_request(EC_HOST_REQUEST_VERSION, CMD_TEST_ID, &next_req,
				  sizeof(next_req));
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_resp, sizeof(expected_resp));
	zassert_equal(mock_ep_out_enqueue_count, 4);
}

ZTEST(ec_host_cmd_usb, test_usb_non_mps_rx_buffer_multi_chunk_direct_then_bounce)
{
	struct ec_host_cmd *hc = (struct ec_host_cmd *)ec_host_cmd_get_hc();
	uint8_t req_buf[(3U * EP_BULK_SIZE) + TEST_TAIL_BYTES];
	uint8_t expected_last;

	hc->rx_ctx.len_max = sizeof(req_buf);
	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	/* Chunk 1: 64 bytes into rx_ctx->buf[0..63]; 144 bytes tailroom caps to 128. */
	send_usb_out_transfer(req_buf, EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, 2U * EP_BULK_SIZE,
		      "Direct continuation must round down to largest full EP_BULK_SIZE multiple");
	zassert_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + EP_BULK_SIZE);

	/* Chunk 2: 128 bytes direct DMA into rx_ctx->buf[64..191]. */
	send_usb_out_transfer(req_buf + EP_BULK_SIZE, 2U * EP_BULK_SIZE);
	zassert_equal(mock_ep_out_enqueue_count, 3);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE);
	zassert_not_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + (3U * EP_BULK_SIZE),
			  "Final sub-MPS tail must use bounce buffer");

	/* Chunk 3: short packet via bounce buffer. */
	send_usb_out_transfer(req_buf + (3U * EP_BULK_SIZE), TEST_TAIL_BYTES);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 4);
}

ZTEST(ec_host_cmd_usb, test_usb_unaligned_partial_out_uses_bounce_and_succeeds)
{
	enum {
		UNALIGNED_PAYLOAD_LEN = 4U,
	};
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	const uint16_t first_chunk = sizeof(struct ec_host_cmd_request_header) + 1U;
	uint8_t req_buf[sizeof(struct ec_host_cmd_request_header) + UNALIGNED_PAYLOAD_LEN];
	uint8_t expected_last;

	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	/* First chunk leaves rx_ctx->len = 9 (unaligned to 8-byte UDC_BUF_ALIGN). */
	send_usb_out_transfer(req_buf, first_chunk);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE);
	zassert_not_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + first_chunk,
			  "Unaligned continuation must use bounce buffer");

	send_usb_out_transfer(req_buf + first_chunk, sizeof(req_buf) - first_chunk);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST(ec_host_cmd_usb, test_usb_unaligned_full_mps_bounce_chunk_succeeds)
{
	const struct ec_host_cmd *hc = ec_host_cmd_get_hc();
	const uint16_t first_chunk = sizeof(struct ec_host_cmd_request_header) + 1U;
	uint8_t req_buf[sizeof(struct ec_host_cmd_request_header) + 1U + EP_BULK_SIZE];
	uint8_t expected_last;

	fill_test_request(req_buf, CMD_ECHO_LAST_ID, sizeof(req_buf));
	expected_last = req_buf[sizeof(req_buf) - 1U];

	/* Unaligned first chunk forces continuation onto the bounce buffer. */
	send_usb_out_transfer(req_buf, first_chunk);
	zassert_equal(mock_ep_out_enqueue_count, 2);
	zassert_not_null(mock_ep_out_buf);
	zassert_equal(mock_ep_out_buf->size, EP_BULK_SIZE);
	zassert_not_equal(mock_ep_out_buf->data, hc->rx_ctx.buf + first_chunk);

	/* Exact EP_BULK_SIZE completion via bounce buffer must succeed. */
	send_usb_out_transfer(req_buf + first_chunk, EP_BULK_SIZE);
	complete_usb_in_transfers(EC_HOST_CMD_SUCCESS, &expected_last, sizeof(expected_last));
	zassert_equal(mock_ep_out_enqueue_count, 3);
}

ZTEST_SUITE(ec_host_cmd_usb, NULL, usb_test_setup, usb_test_before, NULL, NULL);
