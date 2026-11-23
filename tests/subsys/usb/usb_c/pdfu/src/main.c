/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The PDFU Responder driven request by request, and the Initiator pushing
 * images into it. Messages go through a fake usbc_send_ext_msg(), which
 * records Responses and, for the Initiator tests, delivers each message to
 * the other role from a work item, as the USB-C stack thread would.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb_c/pdfu.h>
#include <zephyr/usb_c/pdfu_initiator.h>
#include <zephyr/usb_c/usbc.h>
#include <zephyr/ztest.h>

#include "pdfu_proto.h"

#define MAX_MSG_LEN (2 + 2 + PDFU_DATA_BLOCK_LEN)

static const struct device responder_port = {.name = "responder"};
static const struct device initiator_port = {.name = "initiator"};

static uint8_t image[1024];
static uint32_t image_len;

/* Transport */

struct msg {
	enum pd_ext_msg_type type;
	uint32_t len;
	uint8_t data[MAX_MSG_LEN];
};

K_MSGQ_DEFINE(wire, sizeof(struct msg), 8, 4);

/* Deliver each message to the other role, from a work item */
static bool loopback;
/* Lose the next PDFU_DATA Request, as a dropped chunked message would. */
static bool drop_next_data;
/* Outcomes are delivered by the test, with deliver() */
static bool hold_outcomes;
/* Someone else's message occupies the responder's Protocol Layer */
static bool foreign_busy;

/*
 * Each port's Protocol Layer holds one message, from the call that accepts it
 * until its outcome is reported, as usbc_send_ext_msg() documents.
 */
static bool rsp_outstanding;
static bool req_outstanding;

static uint8_t rsp[MAX_MSG_LEN];
static uint32_t rsp_len;
static int rsp_count;
static uint8_t req[MAX_MSG_LEN];
static uint32_t req_len;
static int req_count;

static void wire_work_cb(struct k_work *work)
{
	static struct msg m;

	ARG_UNUSED(work);

	while (k_msgq_get(&wire, &m, K_NO_WAIT) == 0) {
		if (m.type == PD_EXT_FIRMWARE_UPDATE_REQUEST) {
			pdfu_responder_msg(&responder_port, m.type, m.data, m.len);
		} else {
			pdfu_initiator_msg(&initiator_port, m.type, m.data, m.len);
		}
	}
}

static K_WORK_DEFINE(wire_work, wire_work_cb);

/* Report the outcome of the Response in the responder's Protocol Layer. */
static void deliver(enum usbc_policy_notify_t outcome)
{
	if (rsp_outstanding) {
		rsp_outstanding = false;
		pdfu_responder_notify(&responder_port, outcome);
	}
}

static void outcome_work_cb(struct k_work *work)
{
	ARG_UNUSED(work);

	req_outstanding = false;
	if (!hold_outcomes) {
		deliver(EXT_MSG_SENT);
	}
}

static K_WORK_DEFINE(outcome_work, outcome_work_cb);

int usbc_send_ext_msg(const struct device *dev, const enum pd_ext_msg_type type,
		      const uint8_t *data, const uint32_t len)
{
	static struct msg m;

	zassert_true(len <= MAX_MSG_LEN, "message of %u bytes", len);

	if (type == PD_EXT_FIRMWARE_UPDATE_RESPONSE) {
		zassert_equal_ptr(dev, &responder_port);
		if (foreign_busy || rsp_outstanding) {
			return -EBUSY;
		}
		rsp_outstanding = true;
		memcpy(rsp, data, len);
		rsp_len = len;
		rsp_count++;
	} else {
		zassert_equal_ptr(dev, &initiator_port);
		if (req_outstanding) {
			return -EBUSY;
		}
		req_outstanding = true;
		memcpy(req, data, len);
		req_len = len;
		req_count++;
	}

	/* Reported once the send has returned, as from the stack thread */
	k_work_submit(&outcome_work);

	if (!loopback) {
		return 0;
	}

	if (drop_next_data && type == PD_EXT_FIRMWARE_UPDATE_REQUEST && data[1] == PDFU_REQ_DATA) {
		drop_next_data = false;
		return 0;
	}

	m.type = type;
	m.len = len;
	memcpy(m.data, data, len);
	zassert_ok(k_msgq_put(&wire, &m, K_NO_WAIT));
	k_work_submit(&wire_work);

	return 0;
}

/* Responder backend, into RAM */

static uint8_t store[sizeof(image)];
static uint32_t max_size;
static int begin_status;
static int writes;
static int validate_calls;
static uint32_t validated_len;
static bool aborted;
static bool manifested;

static void get_fw_id(struct pdfu_fw_id *id)
{
	*id = (struct pdfu_fw_id){
		.vid = 0x1234,
		.pid = 0x5678,
		.hw_version = 0x21,
		.si_version = 0x30,
		.fw_version = {1, 2, 3, 4},
		.image_bank = 1,
		.flags = {0x01, 0x03, 0x00, 0x08},
	};
}

static int begin(const uint16_t fw_version[4], uint32_t *max_image_size)
{
	ARG_UNUSED(fw_version);

	*max_image_size = max_size;
	return begin_status;
}

static int write(uint32_t offset, const uint8_t *data, uint32_t len)
{
	zassert_true(offset + len <= sizeof(store));
	memcpy(&store[offset], data, len);
	writes++;
	return 0;
}

static int validate(uint32_t total_len)
{
	validate_calls++;
	validated_len = total_len;
	return (total_len == image_len && memcmp(store, image, total_len) == 0) ? 0 : PDFU_ERR_FILE;
}

static void abort_update(void)
{
	aborted = true;
}

static void manifest(void)
{
	manifested = true;
}

static const struct pdfu_ops ops = {
	.get_fw_id = get_fw_id,
	.begin = begin,
	.write = write,
	.validate = validate,
	.abort = abort_update,
	.manifest = manifest,
};

/* Initiator image source */

static int src_open(uint32_t *size, uint16_t version[4])
{
	*size = image_len;
	version[0] = 2;
	version[1] = 0;
	version[2] = 0;
	version[3] = 0;
	return 0;
}

static int src_read(uint32_t offset, uint8_t *buf, uint32_t len)
{
	memcpy(buf, &image[offset], len);
	return 0;
}

static const struct pdfu_image_src src = {
	.open = src_open,
	.read = src_read,
};

static void reset(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Stop what the previous test left running, and let it drain. */
	loopback = false;
	hold_outcomes = false;
	foreign_busy = false;
	pdfu_initiator_abort();
	k_sleep(K_MSEC(5));

	k_msgq_purge(&wire);
	drop_next_data = false;
	rsp_outstanding = false;
	req_outstanding = false;
	rsp_len = 0;
	rsp_count = 0;
	req_len = 0;
	req_count = 0;
	memset(store, 0, sizeof(store));
	max_size = sizeof(store);
	begin_status = 0;
	writes = 0;
	validate_calls = 0;
	validated_len = 0;
	aborted = false;
	manifested = false;
	for (int i = 0; i < sizeof(image); i++) {
		image[i] = (uint8_t)(i * 7 + 3);
	}
	image_len = 612;

	zassert_ok(pdfu_responder_init(&responder_port, &ops));
	zassert_ok(pdfu_initiator_init(&initiator_port, &src));
}

/* Requests to the responder, and its answers */

static void request(uint8_t type, const uint8_t *payload, uint32_t len)
{
	uint8_t buf[MAX_MSG_LEN] = {PDFU_PROTOCOL_V1_0, type};

	memcpy(&buf[2], payload, len);
	zassert_true(
		pdfu_responder_msg(&responder_port, PD_EXT_FIRMWARE_UPDATE_REQUEST, buf, len + 2));

	/* The Response goes out before the next Request arrives. */
	for (int i = 0; i < 4 && !hold_outcomes && rsp_outstanding; i++) {
		deliver(EXT_MSG_SENT);
	}
}

static void initiate(void)
{
	uint8_t p[8] = {2, 0, 0, 0, 0, 0, 0, 0};

	request(PDFU_REQ_INITIATE, p, sizeof(p));
	zassert_equal(rsp[1], PDFU_RSP_INITIATE);
	zassert_equal(rsp[2], PDFU_OK);
}

static void data_block(uint8_t type, uint16_t index, uint32_t len)
{
	uint8_t p[2 + PDFU_DATA_BLOCK_LEN];

	sys_put_le16(index, p);
	memcpy(&p[2], &image[index * PDFU_DATA_BLOCK_LEN], len);
	request(type, p, 2 + len);
}

/* The last Response was a successful PDFU_DATA one. */
static void expect_data_ok(uint8_t wait, uint16_t next)
{
	zassert_equal(rsp_len, 7);
	zassert_equal(rsp[1], PDFU_RSP_DATA);
	zassert_equal(rsp[2], PDFU_OK, "status %02x", rsp[2]);
	zassert_equal(rsp[3], wait, "WaitTime %u", rsp[3]);
	zassert_equal(rsp[4], 0, "NumDataNR");
	zassert_equal(sys_get_le16(&rsp[5]), next);
}

/* The last Response was an error PDFU_DATA one, Table 4-2. */
static void expect_data_error(uint8_t status)
{
	zassert_equal(rsp_len, 7);
	zassert_equal(rsp[1], PDFU_RSP_DATA);
	zassert_equal(rsp[2], status, "status %02x", rsp[2]);
	zassert_equal(rsp[3], PDFU_WAIT_STOP);
	zassert_equal(sys_get_le16(&rsp[5]), 0);
}

static void expect_validate_rsp(uint8_t status, uint8_t flags)
{
	zassert_equal(rsp_len, 5);
	zassert_equal(rsp[1], PDFU_RSP_VALIDATE);
	zassert_equal(rsp[2], status, "status %02x", rsp[2]);
	zassert_equal(rsp[3], 0, "WaitTime");
	zassert_equal(rsp[4], flags, "Flags");
}

/* The image, as an initiator sends it: two full blocks, then a short one */
static void transfer(void)
{
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	data_block(PDFU_REQ_DATA, 1, 256);
	data_block(PDFU_REQ_DATA, 2, 100);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);
}

/* The partial image was discarded and the responder is back in Enumeration. */
static void expect_reset(void)
{
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_ENUMERATION);
	zassert_true(aborted);
	zassert_equal(pdfu_responder_bytes(), 0);
}

ZTEST(pdfu_responder, test_get_fw_id)
{
	static const uint8_t flags[4] = {0x01, 0x03, 0x00, 0x08};

	request(PDFU_REQ_GET_FW_ID, NULL, 0);

	zassert_equal(rsp_len, 22);
	zassert_equal(rsp[0], PDFU_PROTOCOL_V1_0);
	zassert_equal(rsp[1], PDFU_RSP_GET_FW_ID);
	zassert_equal(rsp[2], PDFU_OK);
	zassert_equal(sys_get_le16(&rsp[3]), 0x1234);
	zassert_equal(sys_get_le16(&rsp[5]), 0x5678);
	zassert_equal(rsp[7], 0x21);
	zassert_equal(rsp[8], 0x30);
	for (int i = 0; i < 4; i++) {
		zassert_equal(sys_get_le16(&rsp[9 + i * 2]), i + 1);
	}
	zassert_equal(rsp[17], 1);
	zassert_mem_equal(&rsp[18], flags, sizeof(flags));
}

ZTEST(pdfu_responder, test_update)
{
	initiate();
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_RECONFIGURATION);
	zassert_equal(rsp[3], 0, "WaitTime");
	zassert_equal(rsp[4] | (rsp[5] << 8) | (rsp[6] << 16), sizeof(store));

	data_block(PDFU_REQ_DATA, 0, 256);
	expect_data_ok(0, 1);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_TRANSFER);
	data_block(PDFU_REQ_DATA, 1, 256);
	expect_data_ok(0, 2);
	/* The short block ends the transfer: no more data, section 4.1.4.2 */
	data_block(PDFU_REQ_DATA, 2, 100);
	expect_data_ok(PDFU_WAIT_STOP, 0);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);
	zassert_equal(pdfu_responder_bytes(), 612);

	request(PDFU_REQ_VALIDATE, NULL, 0);
	expect_validate_rsp(PDFU_OK, PDFU_VALIDATE_FLAG_OK);
	zassert_equal(validated_len, 612);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_MANIFESTATION);

	k_sleep(K_MSEC(1));
	zassert_true(manifested);
	zassert_mem_equal(store, image, 612);
	/* Manifesting returned rather than rebooting: section 4.1.6.2 */
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_ENUMERATION);
	zassert_false(aborted);
}

ZTEST(pdfu_responder, test_manifest_waits_for_sent)
{
	transfer();
	hold_outcomes = true;

	request(PDFU_REQ_VALIDATE, NULL, 0);
	expect_validate_rsp(PDFU_OK, PDFU_VALIDATE_FLAG_OK);

	/* Validated, but the Response has not gone out. */
	k_sleep(K_MSEC(200));
	zassert_false(manifested);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);

	deliver(EXT_MSG_SENT);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_MANIFESTATION);
	k_sleep(K_MSEC(1));
	zassert_true(manifested);
}

ZTEST(pdfu_responder, test_validate_response_not_sent)
{
	int count;

	transfer();
	hold_outcomes = true;

	request(PDFU_REQ_VALIDATE, NULL, 0);
	count = rsp_count;
	deliver(EXT_MSG_NOT_SENT);
	k_sleep(K_MSEC(10));
	zassert_false(manifested);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);

	/* The initiator asks again; the image is not validated twice. */
	request(PDFU_REQ_VALIDATE, NULL, 0);
	zassert_equal(rsp_count, count + 1);
	expect_validate_rsp(PDFU_OK, PDFU_VALIDATE_FLAG_OK);
	zassert_equal(validate_calls, 1);

	deliver(EXT_MSG_SENT);
	k_sleep(K_MSEC(1));
	zassert_true(manifested);
}

ZTEST(pdfu_responder, test_validate_response_busy)
{
	int count;

	transfer();
	hold_outcomes = true;

	/* Another message is in the Protocol Layer: the Response waits. */
	foreign_busy = true;
	count = rsp_count;
	request(PDFU_REQ_VALIDATE, NULL, 0);
	zassert_equal(rsp_count, count);
	k_sleep(K_MSEC(200));
	zassert_false(manifested);

	/* That message's outcome frees the Protocol Layer, and ours goes. */
	foreign_busy = false;
	pdfu_responder_notify(&responder_port, EXT_MSG_SENT);
	zassert_equal(rsp_count, count + 1);
	expect_validate_rsp(PDFU_OK, PDFU_VALIDATE_FLAG_OK);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);
	k_sleep(K_MSEC(1));
	zassert_false(manifested);

	deliver(EXT_MSG_SENT);
	k_sleep(K_MSEC(1));
	zassert_true(manifested);
}

ZTEST(pdfu_responder, test_validated_response_never_sent)
{
	transfer();
	hold_outcomes = true;

	request(PDFU_REQ_VALIDATE, NULL, 0);
	deliver(EXT_MSG_NOT_SENT);

	/*
	 * No more PDFU_VALIDATE Requests: the initiator gave up, after its
	 * ValidateResend retries of 60 ms each.
	 */
	k_sleep(K_MSEC(200));
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);
	k_sleep(K_MSEC(100));
	expect_reset();
	zassert_false(manifested);
}

ZTEST(pdfu_responder, test_whole_blocks_then_validate)
{
	image_len = 512;
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	data_block(PDFU_REQ_DATA, 1, 256);
	expect_data_ok(0, 2);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_TRANSFER);

	/* No short block: VALIDATE ends the transfer. */
	request(PDFU_REQ_VALIDATE, NULL, 0);
	expect_validate_rsp(PDFU_OK, PDFU_VALIDATE_FLAG_OK);
	zassert_equal(validated_len, 512);
}

ZTEST(pdfu_responder, test_zero_length_final_block)
{
	image_len = 512;
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	data_block(PDFU_REQ_DATA, 1, 256);
	data_block(PDFU_REQ_DATA, 2, 0);

	expect_data_ok(PDFU_WAIT_STOP, 0);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);
	zassert_equal(writes, 2);
}

ZTEST(pdfu_responder, test_zero_length_block_first)
{
	initiate();
	data_block(PDFU_REQ_DATA, 0, 0);

	expect_data_error(PDFU_ERR_NOTDONE);
	expect_reset();
}

ZTEST(pdfu_responder, test_repeated_block_acked_once)
{
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	data_block(PDFU_REQ_DATA, 0, 256);

	expect_data_ok(0, 1);
	zassert_equal(writes, 1);
	zassert_equal(pdfu_responder_bytes(), 256);
}

ZTEST(pdfu_responder, test_final_block_repeated)
{
	int count;

	transfer();
	count = rsp_count;

	data_block(PDFU_REQ_DATA, 2, 100);

	zassert_equal(rsp_count, count + 1);
	expect_data_ok(PDFU_WAIT_STOP, 0);
	zassert_equal(writes, 3);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_VALIDATION);
}

ZTEST(pdfu_responder, test_block_out_of_order)
{
	initiate();

	/* Block 0 went missing: the Response asks for it (Table 5-22). */
	data_block(PDFU_REQ_DATA, 1, 256);
	expect_data_ok(0, 0);
	zassert_equal(writes, 0);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_TRANSFER);

	data_block(PDFU_REQ_DATA, 0, 256);
	expect_data_ok(0, 1);
	zassert_equal(writes, 1);
}

ZTEST(pdfu_responder, test_overrun)
{
	max_size = 300;
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	expect_data_ok(0, 1);
	data_block(PDFU_REQ_DATA, 1, 256);

	expect_data_error(PDFU_ERR_ADDRESS);
	expect_reset();
}

/* Refused out of phase, Table 5-32, with the Response's own layout. */
static void expect_unexpected(uint8_t rsp_type, uint32_t len)
{
	zassert_equal(rsp_len, len);
	zassert_equal(rsp[1], rsp_type);
	zassert_equal(rsp[2], PDFU_ERR_UNEXPECTED_REQUEST);
}

ZTEST(pdfu_responder, test_unexpected_requests)
{
	uint8_t p[8] = {2};

	data_block(PDFU_REQ_DATA, 0, 256);
	expect_unexpected(PDFU_RSP_DATA, 7);
	zassert_equal(rsp[3], PDFU_WAIT_STOP);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_ENUMERATION);
	zassert_false(aborted);

	/* Section 5.7: each ends the update. */
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	request(PDFU_REQ_GET_FW_ID, NULL, 0);
	expect_unexpected(PDFU_RSP_GET_FW_ID, 22);
	expect_reset();

	aborted = false;
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	request(PDFU_REQ_INITIATE, p, sizeof(p));
	expect_unexpected(PDFU_RSP_INITIATE, 7);
	zassert_equal(rsp[3], PDFU_WAIT_STOP);
	expect_reset();

	aborted = false;
	initiate();
	request(PDFU_REQ_VALIDATE, NULL, 0);
	expect_unexpected(PDFU_RSP_VALIDATE, 5);
	zassert_equal(rsp[3], PDFU_WAIT_STOP);
	expect_reset();
	zassert_equal(validate_calls, 0);
}

ZTEST(pdfu_responder, test_reserved_request)
{
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);

	/* Section 5.7: MessageType masked with 7Fh */
	request(0x88, NULL, 0);
	expect_unexpected(0x08, 3);
	expect_reset();

	request(0x10, NULL, 0);
	expect_unexpected(0x10, 3);
}

ZTEST(pdfu_responder, test_vendor_request)
{
	uint8_t p[4] = {0x34, 0x12, 0xaa, 0xbb};

	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);

	/* Table 5-32: unexpected, with the VID from the Request */
	request(PDFU_REQ_VENDOR, p, sizeof(p));
	zassert_equal(rsp_len, 5);
	zassert_equal(rsp[1], PDFU_RSP_VENDOR);
	zassert_equal(rsp[2], PDFU_ERR_UNEXPECTED_REQUEST);
	zassert_equal(sys_get_le16(&rsp[3]), 0x1234);
	expect_reset();
}

ZTEST(pdfu_responder, test_pause_refused)
{
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);

	request(PDFU_REQ_DATA_PAUSE, NULL, 0);

	/* Table 5-26: the status alone */
	zassert_equal(rsp_len, 3);
	zassert_equal(rsp[1], PDFU_RSP_DATA_PAUSE);
	zassert_equal(rsp[2], PDFU_ERR_REJECT_PAUSE);
	/* Section 4.1.4: refusing discards the partial image. */
	expect_reset();

	data_block(PDFU_REQ_DATA, 1, 256);
	expect_unexpected(PDFU_RSP_DATA, 7);
	zassert_equal(writes, 1);
}

ZTEST(pdfu_responder, test_abort)
{
	int count;

	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	count = rsp_count;

	request(PDFU_REQ_ABORT, NULL, 0);

	zassert_equal(rsp_count, count, "PDFU_ABORT is never answered");
	expect_reset();
}

ZTEST(pdfu_responder, test_data_nr_unanswered)
{
	int count;

	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	count = rsp_count;

	data_block(PDFU_REQ_DATA_NR, 1, 256);

	zassert_equal(rsp_count, count);
	zassert_equal(pdfu_responder_bytes(), 512);
}

ZTEST(pdfu_responder, test_validation_fails)
{
	transfer();
	/* What arrived no longer matches what the backend expects. */
	image[600] ^= 0xff;

	request(PDFU_REQ_VALIDATE, NULL, 0);

	expect_validate_rsp(PDFU_ERR_FILE, 0);
	expect_reset();
	k_sleep(K_MSEC(200));
	zassert_false(manifested);
}

ZTEST(pdfu_responder, test_initiate_refused)
{
	uint8_t p[8] = {0};

	begin_status = PDFU_ERR_TARGET;
	request(PDFU_REQ_INITIATE, p, sizeof(p));

	zassert_equal(rsp_len, 7);
	zassert_equal(rsp[2], PDFU_ERR_TARGET);
	zassert_equal(rsp[3], PDFU_WAIT_STOP);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_ENUMERATION);
}

/*
 * tPDFUNextRequestRcvd for a Data Block: 30 ms for each of 1 + 10 chunks; for
 * PDFU_VALIDATE, 1 + 1. The tests look half way between expected events.
 */
#define DATA_WAIT_MS     330
#define VALIDATE_WAIT_MS 60

ZTEST(pdfu_responder, test_initiator_gone_in_transfer)
{
	int count;

	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);
	count = rsp_count;
	rsp_len = 0;

	/* Section 4.1.4.2: the last Response again, DataResend times */
	k_sleep(K_MSEC(DATA_WAIT_MS * 3 / 2));
	zassert_equal(rsp_count, count + 1);
	expect_data_ok(0, 1);

	k_sleep(K_MSEC(DATA_WAIT_MS * 2));
	zassert_equal(rsp_count, count + 3);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_TRANSFER);
	zassert_false(aborted);

	/* Then back to Enumeration. */
	k_sleep(K_MSEC(DATA_WAIT_MS));
	zassert_equal(rsp_count, count + 3);
	expect_reset();
}

ZTEST(pdfu_responder, test_initiator_back_in_time)
{
	initiate();
	data_block(PDFU_REQ_DATA, 0, 256);

	/* Resent once, then the Initiator carries on. */
	k_sleep(K_MSEC(DATA_WAIT_MS * 3 / 2));
	data_block(PDFU_REQ_DATA, 1, 256);
	expect_data_ok(0, 2);

	/* With DataResend resends to go again */
	k_sleep(K_MSEC(DATA_WAIT_MS * 7 / 2));
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_TRANSFER);
	zassert_false(aborted);
	data_block(PDFU_REQ_DATA, 2, 100);
	expect_data_ok(PDFU_WAIT_STOP, 0);
}

ZTEST(pdfu_responder, test_initiator_gone_after_initiate)
{
	int count;

	initiate();
	count = rsp_count;

	/* Section 4.1.3.2: the PDFU_INITIATE Response, DataResend times */
	k_sleep(K_MSEC(DATA_WAIT_MS * 3 / 2));
	zassert_equal(rsp_count, count + 1);
	zassert_equal(rsp[1], PDFU_RSP_INITIATE);

	k_sleep(K_MSEC(DATA_WAIT_MS * 3));
	zassert_equal(rsp_count, count + 3);
	expect_reset();
}

ZTEST(pdfu_responder, test_initiator_gone_before_validate)
{
	int count;

	transfer();
	count = rsp_count;

	/* Section 4.1.5.2: the last PDFU_DATA Response, ValidateResend times */
	k_sleep(K_MSEC(VALIDATE_WAIT_MS * 3 / 2));
	zassert_equal(rsp_count, count + 1);
	expect_data_ok(PDFU_WAIT_STOP, 0);

	k_sleep(K_MSEC(VALIDATE_WAIT_MS * 3));
	zassert_equal(rsp_count, count + 3);
	expect_reset();
}

ZTEST_SUITE(pdfu_responder, NULL, NULL, reset, NULL, NULL);

/* The initiator, pushing into the responder */

static struct pdfu_initiator_status push(const struct pdfu_initiator_faults *faults)
{
	struct pdfu_initiator_status st;

	loopback = true;
	zassert_ok(pdfu_initiator_start(faults));

	for (int i = 0; i < 400; i++) {
		pdfu_initiator_status(&st);
		if (st.state > PDFU_INIT_VALIDATE) {
			return st;
		}
		k_sleep(K_MSEC(10));
	}

	zassert_unreachable("still in %s after 4 s", pdfu_initiator_state_name(st.state));
	return st;
}

ZTEST(pdfu_initiator, test_push)
{
	struct pdfu_initiator_status st = push(NULL);

	zassert_equal(st.state, PDFU_INIT_DONE, "%s: %s", pdfu_initiator_state_name(st.state),
		      st.error);
	zassert_equal(st.bytes_sent, 612);
	zassert_equal(st.blocks_sent, 3);
	zassert_equal(st.responder_version[3], 4);
	zassert_mem_equal(store, image, 612);
	k_sleep(K_MSEC(10));
	zassert_true(manifested);
	zassert_false(aborted);
}

ZTEST(pdfu_initiator, test_push_whole_blocks)
{
	struct pdfu_initiator_status st;

	image_len = 512;
	st = push(NULL);

	zassert_equal(st.state, PDFU_INIT_DONE, "%s", st.error);
	zassert_equal(validated_len, 512);
}

ZTEST(pdfu_initiator, test_push_aborted)
{
	struct pdfu_initiator_faults faults = {.abort_after = 1};
	struct pdfu_initiator_status st = push(&faults);

	zassert_equal(st.state, PDFU_INIT_ABORTED);
	k_sleep(K_MSEC(50));
	zassert_true(aborted);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_ENUMERATION);
}

ZTEST(pdfu_initiator, test_push_corrupt)
{
	struct pdfu_initiator_faults faults = {.corrupt_block = 2};
	struct pdfu_initiator_status st = push(&faults);

	zassert_equal(st.state, PDFU_INIT_FAILED);
	zassert_equal(st.last_status, PDFU_ERR_FILE);
	k_sleep(K_MSEC(200));
	zassert_false(manifested);
	zassert_equal(pdfu_responder_phase(), PDFU_PHASE_ENUMERATION);
}

ZTEST(pdfu_initiator, test_push_lost_request)
{
	struct pdfu_initiator_status st;

	drop_next_data = true;
	st = push(NULL);

	zassert_equal(st.state, PDFU_INIT_DONE, "%s", st.error);
	zassert_mem_equal(store, image, 612);
}

ZTEST(pdfu_initiator, test_busy)
{
	struct pdfu_initiator_status st;

	loopback = true;
	zassert_ok(pdfu_initiator_start(NULL));
	zassert_equal(pdfu_initiator_start(NULL), -EBUSY);
	pdfu_initiator_abort();
	pdfu_initiator_status(&st);
	zassert_equal(st.state, PDFU_INIT_ABORTED);
	k_sleep(K_MSEC(50));
}

ZTEST_SUITE(pdfu_initiator, NULL, NULL, reset, NULL, NULL);

/* The initiator against hand-made Responses */

/* Wait for the initiator's @p n th Request, and check its type. */
static void expect_req(int n, uint8_t type)
{
	for (int i = 0; i < 1000 && req_count < n; i++) {
		k_sleep(K_MSEC(1));
	}
	zassert_equal(req_count, n, "%d requests, expected %d", req_count, n);
	zassert_equal(req[1], type, "request %02x, expected %02x", req[1], type);
}

static uint16_t req_block(void)
{
	return sys_get_le16(&req[2]);
}

static void answer(uint8_t type, const uint8_t *payload, uint32_t len)
{
	uint8_t buf[MAX_MSG_LEN] = {PDFU_PROTOCOL_V1_0, type};

	memcpy(&buf[2], payload, len);
	zassert_true(
		pdfu_initiator_msg(&initiator_port, PD_EXT_FIRMWARE_UPDATE_RESPONSE, buf, len + 2));
}

static void answer_get_fw_id(void)
{
	uint8_t p[20] = {PDFU_OK};

	answer(PDFU_RSP_GET_FW_ID, p, sizeof(p));
}

static void answer_initiate(uint8_t wait)
{
	/* Up to 1024 bytes */
	uint8_t p[5] = {PDFU_OK, wait, 0x00, 0x04, 0x00};

	answer(PDFU_RSP_INITIATE, p, sizeof(p));
}

static void answer_data(uint8_t wait, uint16_t next)
{
	uint8_t p[5] = {PDFU_OK, wait, 0};

	sys_put_le16(next, &p[3]);
	answer(PDFU_RSP_DATA, p, sizeof(p));
}

static void answer_validate(uint8_t status, uint8_t wait, uint8_t flags)
{
	uint8_t p[3] = {status, wait, flags};

	answer(PDFU_RSP_VALIDATE, p, sizeof(p));
}

static enum pdfu_initiator_state initiator_state(void)
{
	struct pdfu_initiator_status st;

	pdfu_initiator_status(&st);
	return st.state;
}

/* Through to the first PDFU_DATA Request, Request 3 */
static void start_to_data(void)
{
	zassert_ok(pdfu_initiator_start(NULL));
	expect_req(1, PDFU_REQ_GET_FW_ID);
	answer_get_fw_id();
	expect_req(2, PDFU_REQ_INITIATE);
	answer_initiate(0);
	expect_req(3, PDFU_REQ_DATA);
	zassert_equal(req_block(), 0);
}

/* Through to the PDFU_VALIDATE Request, Request 6 */
static void start_to_validate(void)
{
	start_to_data();
	answer_data(0, 1);
	expect_req(4, PDFU_REQ_DATA);
	answer_data(0, 2);
	expect_req(5, PDFU_REQ_DATA);
	zassert_equal(req_len, 4 + 100);
	answer_data(PDFU_WAIT_STOP, 0);
	expect_req(6, PDFU_REQ_VALIDATE);
}

ZTEST(pdfu_initiator_script, test_initiate_wait_time)
{
	zassert_ok(pdfu_initiator_start(NULL));
	expect_req(1, PDFU_REQ_GET_FW_ID);
	answer_get_fw_id();
	expect_req(2, PDFU_REQ_INITIATE);

	/* Table 5-20: in units of 10 ms, then PDFU_INITIATE again */
	answer_initiate(3);
	k_sleep(K_MSEC(25));
	zassert_equal(req_count, 2);
	expect_req(3, PDFU_REQ_INITIATE);

	answer_initiate(0);
	expect_req(4, PDFU_REQ_DATA);
}

ZTEST(pdfu_initiator_script, test_validate_needs_flag)
{
	start_to_validate();

	/* OK without the success flag is not a successful validation. */
	answer_validate(PDFU_OK, 0, 0);
	zassert_equal(initiator_state(), PDFU_INIT_FAILED);
}

ZTEST(pdfu_initiator_script, test_validate_wait_time)
{
	start_to_validate();

	/* Table 5-24: in ms, then PDFU_VALIDATE again */
	answer_validate(PDFU_OK, 20, 0);
	k_sleep(K_MSEC(15));
	zassert_equal(req_count, 6);
	expect_req(7, PDFU_REQ_VALIDATE);

	answer_validate(PDFU_OK, 0, PDFU_VALIDATE_FLAG_OK);
	zassert_equal(initiator_state(), PDFU_INIT_DONE);
}

ZTEST(pdfu_initiator_script, test_validate_refused)
{
	start_to_validate();

	answer_validate(PDFU_ERR_UNEXPECTED_REQUEST, PDFU_WAIT_STOP, 0);
	zassert_equal(initiator_state(), PDFU_INIT_FAILED);
}

ZTEST(pdfu_initiator_script, test_late_response_does_not_stall)
{
	zassert_ok(pdfu_initiator_start(NULL));
	expect_req(1, PDFU_REQ_GET_FW_ID);
	answer_get_fw_id();
	expect_req(2, PDFU_REQ_INITIATE);

	/* A second GET_FW_ID Response, late: section 5.7, ask again. */
	answer_get_fw_id();
	expect_req(3, PDFU_REQ_INITIATE);

	/* Still waiting for a Response, so still retrying. */
	k_sleep(K_MSEC(70));
	expect_req(4, PDFU_REQ_INITIATE);

	answer_initiate(0);
	expect_req(5, PDFU_REQ_DATA);
}

ZTEST(pdfu_initiator_script, test_repeated_data_response_ignored)
{
	start_to_data();
	answer_data(0, 1);
	expect_req(4, PDFU_REQ_DATA);
	zassert_equal(req_block(), 1);

	/* The same Response again, to a resent copy of block 0's Request */
	answer_data(0, 1);
	k_sleep(K_MSEC(5));
	zassert_equal(req_count, 4);

	/* Block 1's own Response is still awaited, and asked for in time. */
	k_sleep(K_MSEC(340));
	expect_req(5, PDFU_REQ_DATA);
	zassert_equal(req_block(), 1);

	answer_data(0, 2);
	expect_req(6, PDFU_REQ_DATA);
	zassert_equal(req_block(), 2);
}

ZTEST(pdfu_initiator_script, test_data_block_num_followed)
{
	start_to_data();

	/* Table 5-22: the next block may not follow the one sent. */
	answer_data(0, 2);
	expect_req(4, PDFU_REQ_DATA);
	zassert_equal(req_block(), 2);

	answer_data(0, 1);
	expect_req(5, PDFU_REQ_DATA);
	zassert_equal(req_block(), 1);

	answer_data(0, 3);
	zassert_equal(initiator_state(), PDFU_INIT_FAILED);
}

ZTEST(pdfu_initiator_script, test_responder_stops_early)
{
	start_to_data();

	/* Table 4-1: no more data, with blocks still to send */
	answer_data(PDFU_WAIT_STOP, 0);
	zassert_equal(initiator_state(), PDFU_INIT_FAILED);
	expect_req(4, PDFU_REQ_ABORT);
}

ZTEST_SUITE(pdfu_initiator_script, NULL, NULL, reset, NULL, NULL);
