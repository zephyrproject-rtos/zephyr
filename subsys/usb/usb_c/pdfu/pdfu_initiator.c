/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * PDFU Initiator, USB PD Firmware Update Specification, Revision 1.0,
 * sections 4 and 5.
 *
 * One request is outstanding at a time. Requests go out from a work item, so
 * the WaitTime a responder asks for can be honoured without blocking the USB-C
 * thread; responses arrive on that thread and only decide what is next.
 */

#include <zephyr/usb_c/pdfu_initiator.h>

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb_c/usbc.h>

#include "pdfu_proto.h"

LOG_MODULE_REGISTER(usbc_pdfu_initiator, CONFIG_USBC_PDFU_LOG_LEVEL);

/* Retries while the Protocol Layer is still busy with the previous message. */
#define PDFU_SEND_RETRY_MS 5
#define PDFU_SEND_RETRIES  100

#define PDFU_PROGRESS_EVERY 64

static void pdfu_send_work_cb(struct k_work *work);
static void pdfu_timeout_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(pdfu_send_work, pdfu_send_work_cb);
static K_WORK_DELAYABLE_DEFINE(pdfu_timeout_work, pdfu_timeout_cb);
static K_MUTEX_DEFINE(pdfu_lock);

static struct {
	const struct device *port;
	const struct pdfu_image_src *src;
	struct pdfu_initiator_faults faults;
	struct pdfu_initiator_status st;
	uint16_t version[4];
	/** Block index to send next */
	uint16_t next_block;
	/** True once the block with fewer than 256 bytes has been sent */
	bool last_sent;
	int send_retries;
	int rsp_retries;
	/** The current Request has been sent and its Response is awaited */
	bool awaiting;
	k_timepoint_t deadline;
	int64_t started_ms;
} init;

const char *pdfu_initiator_state_name(enum pdfu_initiator_state state)
{
	switch (state) {
	case PDFU_INIT_IDLE:
		return "idle";
	case PDFU_INIT_GET_FW_ID:
		return "get_fw_id";
	case PDFU_INIT_INITIATE:
		return "initiate";
	case PDFU_INIT_DATA:
		return "data";
	case PDFU_INIT_VALIDATE:
		return "validate";
	case PDFU_INIT_DONE:
		return "done";
	case PDFU_INIT_ABORTED:
		return "aborted";
	case PDFU_INIT_FAILED:
		return "failed";
	default:
		return "?";
	}
}

static bool pdfu_running(void)
{
	return init.st.state >= PDFU_INIT_GET_FW_ID && init.st.state <= PDFU_INIT_VALIDATE;
}

static void pdfu_send_abort(void)
{
	uint8_t req[2] = {PDFU_PROTOCOL_V1_0, PDFU_REQ_ABORT};

	/* Never answered, so nothing to wait for. */
	(void)usbc_send_ext_msg(init.port, PD_EXT_FIRMWARE_UPDATE_REQUEST, req, sizeof(req));
}

static void pdfu_finish(enum pdfu_initiator_state state, const char *error)
{
	init.awaiting = false;
	k_work_cancel_delayable(&pdfu_timeout_work);
	k_work_cancel_delayable(&pdfu_send_work);

	/*
	 * A responder left mid-transfer refuses everything but PDFU_INITIATE
	 * and PDFU_ABORT, which made one failure fail every push after it.
	 */
	if (state == PDFU_INIT_FAILED || state == PDFU_INIT_ABORTED) {
		pdfu_send_abort();
	}

	init.st.state = state;
	init.st.error = error;
	init.st.elapsed_ms = (uint32_t)(k_uptime_get() - init.started_ms);

	if (state == PDFU_INIT_DONE) {
		LOG_INF("done: %u bytes in %u blocks, %u ms", init.st.bytes_sent,
			init.st.blocks_sent, init.st.elapsed_ms);
	} else if (error != NULL) {
		LOG_ERR("%s after %u bytes: %s", pdfu_initiator_state_name(state),
			init.st.bytes_sent, error);
	} else {
		LOG_WRN("%s after %u bytes", pdfu_initiator_state_name(state), init.st.bytes_sent);
	}
}

/* Queue the request for the current state, after @p wait_ms. */
static void pdfu_next(uint32_t wait_ms)
{
	init.awaiting = false;
	k_work_cancel_delayable(&pdfu_timeout_work);
	init.send_retries = 0;
	init.rsp_retries = 0;
	k_work_reschedule(&pdfu_send_work, K_MSEC(wait_ms));
}

/* Table 6-1: times the current Request is resent when no Response comes */
static int pdfu_resends(void)
{
	switch (init.st.state) {
	case PDFU_INIT_GET_FW_ID:
		return PDFU_ENUMERATE_RESEND;
	case PDFU_INIT_INITIATE:
		return PDFU_RECONFIGURE_RESEND;
	case PDFU_INIT_DATA:
		return PDFU_DATA_RESEND;
	default:
		return PDFU_VALIDATE_RESEND;
	}
}

/* Send the current Request again, if it has not been sent too often already. */
static void pdfu_reissue(const char *why)
{
	init.awaiting = false;
	k_work_cancel_delayable(&pdfu_timeout_work);

	if (init.rsp_retries++ >= pdfu_resends()) {
		pdfu_finish(PDFU_INIT_FAILED, "no response");
		return;
	}

	LOG_WRN("%s in %s, asking again", why, pdfu_initiator_state_name(init.st.state));
	init.send_retries = 0;
	k_work_reschedule(&pdfu_send_work, K_NO_WAIT);
}

static int pdfu_build(uint8_t *buf, uint32_t *len)
{
	buf[0] = PDFU_PROTOCOL_V1_0;

	switch (init.st.state) {
	case PDFU_INIT_GET_FW_ID:
		buf[1] = PDFU_REQ_GET_FW_ID;
		*len = 2;
		return 0;

	case PDFU_INIT_INITIATE:
		buf[1] = PDFU_REQ_INITIATE;
		for (int i = 0; i < 4; i++) {
			sys_put_le16(init.version[i], &buf[2 + i * 2]);
		}
		*len = 10;
		return 0;

	case PDFU_INIT_DATA: {
		uint32_t offset = (uint32_t)init.next_block * PDFU_DATA_BLOCK_LEN;
		uint32_t n = MIN(init.st.size - MIN(offset, init.st.size), PDFU_DATA_BLOCK_LEN);
		int err;

		buf[1] = PDFU_REQ_DATA;
		sys_put_le16(init.next_block, &buf[2]);

		/*
		 * An image that is a whole number of blocks still needs a short
		 * block to end the transfer, so the last one is empty.
		 */
		if (n > 0) {
			err = init.src->read(offset, &buf[4], n);
			if (err) {
				return err;
			}
		}

		if (init.faults.corrupt_block != 0 &&
		    init.next_block + 1 == init.faults.corrupt_block && n > 0) {
			LOG_WRN("corrupting block %u", init.next_block);
			buf[4] ^= 0xff;
		}

		init.last_sent = n < PDFU_DATA_BLOCK_LEN;
		*len = 4 + n;
		return 0;
	}

	case PDFU_INIT_VALIDATE:
		buf[1] = PDFU_REQ_VALIDATE;
		*len = 2;
		return 0;

	default:
		return -EINVAL;
	}
}

static void pdfu_send_work_cb(struct k_work *work)
{
	uint8_t buf[PDFU_MAX_REQ_LEN];
	uint32_t len = 0;
	k_timeout_t timeout;
	int err;

	ARG_UNUSED(work);

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	if (!pdfu_running()) {
		k_mutex_unlock(&pdfu_lock);
		return;
	}

	err = pdfu_build(buf, &len);
	if (err) {
		pdfu_finish(PDFU_INIT_FAILED, "image read failed");
		k_mutex_unlock(&pdfu_lock);
		return;
	}

	err = usbc_send_ext_msg(init.port, PD_EXT_FIRMWARE_UPDATE_REQUEST, buf, len);
	if (err == -EBUSY && ++init.send_retries < PDFU_SEND_RETRIES) {
		k_work_reschedule(&pdfu_send_work, K_MSEC(PDFU_SEND_RETRY_MS));
		k_mutex_unlock(&pdfu_lock);
		return;
	}
	if (err) {
		LOG_ERR("send failed (%d)", err);
		pdfu_finish(PDFU_INIT_FAILED, "could not send a request");
		k_mutex_unlock(&pdfu_lock);
		return;
	}

	/* tPDFUResponseRcvd, Table 5-30; every Response fits in one chunk */
	timeout = K_MSEC(PDFU_ROUND_TRIP_MS(len, PDFU_MAX_RSP_LEN));
	init.awaiting = true;
	init.deadline = sys_timepoint_calc(timeout);
	k_work_reschedule(&pdfu_timeout_work, timeout);
	k_mutex_unlock(&pdfu_lock);
}

static void pdfu_timeout_cb(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&pdfu_lock, K_FOREVER);
	/* Not if a Response came, or the Request went again, while this waited */
	if (pdfu_running() && init.awaiting && sys_timepoint_expired(init.deadline)) {
		pdfu_reissue("no response");
	}
	k_mutex_unlock(&pdfu_lock);
}

static void pdfu_on_get_fw_id(const uint8_t *p, uint32_t len)
{
	if (len < 20 || p[0] != PDFU_OK) {
		init.st.last_status = len > 0 ? p[0] : PDFU_ERR_UNKNOWN;
		pdfu_finish(PDFU_INIT_FAILED, "GET_FW_ID refused");
		return;
	}

	for (int i = 0; i < 4; i++) {
		init.st.responder_version[i] = sys_get_le16(&p[7 + i * 2]);
	}

	LOG_INF("responder runs v%u.%u.%u.%u, offering v%u.%u.%u.%u, %u bytes",
		init.st.responder_version[0], init.st.responder_version[1],
		init.st.responder_version[2], init.st.responder_version[3], init.version[0],
		init.version[1], init.version[2], init.version[3], init.st.size);

	init.st.state = PDFU_INIT_INITIATE;
	pdfu_next(0);
}

static void pdfu_on_initiate(const uint8_t *p, uint32_t len)
{
	uint32_t max_size;

	if (len < 2 || p[0] != PDFU_OK) {
		init.st.last_status = len > 0 ? p[0] : PDFU_ERR_UNKNOWN;
		pdfu_finish(PDFU_INIT_FAILED, "PDFU_INITIATE refused");
		return;
	}

	if (p[1] == PDFU_WAIT_STOP) {
		pdfu_finish(PDFU_INIT_FAILED, "responder cannot continue");
		return;
	}

	/* Table 5-20: still reconfiguring, ask again after WaitTime x 10 ms */
	if (p[1] != 0) {
		LOG_INF("responder reconfiguring, asking again in %u ms", p[1] * 10);
		pdfu_next(p[1] * 10);
		return;
	}

	if (len >= 5) {
		max_size = p[2] | (p[3] << 8) | ((p[4] & 0x0f) << 16);
		if (init.st.size > max_size) {
			pdfu_finish(PDFU_INIT_FAILED, "image larger than the responder takes");
			return;
		}
	}

	init.next_block = 0;
	init.last_sent = false;
	init.st.state = PDFU_INIT_DATA;
	pdfu_next(0);
}

static void pdfu_validate_next(uint32_t wait_ms)
{
	init.st.bytes_sent = init.st.size;
	init.st.blocks_sent = init.next_block + 1;
	init.st.state = PDFU_INIT_VALIDATE;
	pdfu_next(wait_ms);
}

static void pdfu_on_data(const uint8_t *p, uint32_t len)
{
	uint16_t next;

	if (len < 5 || p[0] != PDFU_OK) {
		init.st.last_status = len > 0 ? p[0] : PDFU_ERR_UNKNOWN;
		pdfu_finish(PDFU_INIT_FAILED, "data block refused");
		return;
	}

	/* Table 4-1: the responder takes no more data */
	if (p[1] == PDFU_WAIT_STOP) {
		if (init.last_sent) {
			pdfu_validate_next(0);
		} else {
			pdfu_finish(PDFU_INIT_FAILED, "responder stopped the transfer early");
		}
		return;
	}

	next = sys_get_le16(&p[3]);

	/*
	 * The block in flight is the one this names. Responses come in order,
	 * so this one answers an earlier copy of the Request that moved us
	 * here, which was resent when its Response was late. The Response to
	 * the block in flight is still to come.
	 */
	if (next == init.next_block) {
		LOG_DBG("ignoring a repeated response for block %u", next);
		return;
	}

	if (init.last_sent && next == init.next_block + 1) {
		pdfu_validate_next(p[1]);
		return;
	}

	/*
	 * The block to send next, which may not follow the one sent (Table
	 * 5-22): the responder skips blocks it does not need and asks again
	 * for one it missed. Block size / 256 is the last, short or empty.
	 */
	if ((uint32_t)next * PDFU_DATA_BLOCK_LEN > init.st.size) {
		pdfu_finish(PDFU_INIT_FAILED, "responder asked for a block past the end");
		return;
	}

	if (next != init.next_block + 1) {
		LOG_WRN("responder asked for block %u after block %u", next, init.next_block);
	}

	init.st.bytes_sent = MIN((uint32_t)next * PDFU_DATA_BLOCK_LEN, init.st.size);
	init.st.blocks_sent = next;

	if ((next % PDFU_PROGRESS_EVERY) == 0) {
		LOG_INF("%u of %u bytes", init.st.bytes_sent, init.st.size);
	}

	if (init.faults.abort_after != 0 && next >= init.faults.abort_after) {
		pdfu_finish(PDFU_INIT_ABORTED, NULL);
		return;
	}

	init.next_block = next;
	pdfu_next(p[1]);
}

static void pdfu_on_validate(const uint8_t *p, uint32_t len)
{
	if (len < 2) {
		pdfu_finish(PDFU_INIT_FAILED, "short validate response");
		return;
	}

	init.st.last_status = p[0];

	/* Table 5-24 */
	if (p[1] == PDFU_WAIT_STOP) {
		pdfu_finish(PDFU_INIT_FAILED, "responder cannot validate");
		return;
	}

	/* Still checking: ask again once the WaitTime, in ms, has passed. */
	if (p[1] != 0) {
		pdfu_next(p[1]);
		return;
	}

	if (len < 3 || p[0] != PDFU_OK || !(p[2] & PDFU_VALIDATE_FLAG_OK)) {
		pdfu_finish(PDFU_INIT_FAILED, "image did not validate");
		return;
	}

	pdfu_finish(PDFU_INIT_DONE, NULL);
}

static uint8_t pdfu_expected_rsp(void)
{
	switch (init.st.state) {
	case PDFU_INIT_GET_FW_ID:
		return PDFU_RSP_GET_FW_ID;
	case PDFU_INIT_INITIATE:
		return PDFU_RSP_INITIATE;
	case PDFU_INIT_DATA:
		return PDFU_RSP_DATA;
	case PDFU_INIT_VALIDATE:
		return PDFU_RSP_VALIDATE;
	default:
		return 0;
	}
}

bool pdfu_initiator_msg(const struct device *port, enum pd_ext_msg_type type, const uint8_t *data,
			uint32_t len)
{
	uint8_t rsp;

	if (init.src == NULL || port != init.port || type != PD_EXT_FIRMWARE_UPDATE_RESPONSE) {
		return false;
	}

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	/*
	 * Nothing is awaited while a WaitTime runs before the next Request.
	 * A Response then can only be a late copy, answering a Request that
	 * was resent.
	 */
	if (!pdfu_running() || !init.awaiting) {
		k_mutex_unlock(&pdfu_lock);
		return true;
	}

	rsp = len >= 2 ? data[1] : 0;

	/* Section 5.7: ignore a Response to another Request and ask again. */
	if (len < 2 || data[0] != PDFU_PROTOCOL_V1_0 || rsp != pdfu_expected_rsp()) {
		LOG_WRN("response %02x is not for this request", rsp);
		pdfu_reissue("wrong response");
		k_mutex_unlock(&pdfu_lock);
		return true;
	}

	data += 2;
	len -= 2;

	switch (init.st.state) {
	case PDFU_INIT_GET_FW_ID:
		pdfu_on_get_fw_id(data, len);
		break;
	case PDFU_INIT_INITIATE:
		pdfu_on_initiate(data, len);
		break;
	case PDFU_INIT_DATA:
		pdfu_on_data(data, len);
		break;
	case PDFU_INIT_VALIDATE:
		pdfu_on_validate(data, len);
		break;
	default:
		break;
	}

	k_mutex_unlock(&pdfu_lock);

	return true;
}

int pdfu_initiator_start(const struct pdfu_initiator_faults *faults)
{
	int err;

	if (init.src == NULL) {
		return -ENODEV;
	}

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	if (pdfu_running()) {
		k_mutex_unlock(&pdfu_lock);
		return -EBUSY;
	}

	memset(&init.st, 0, sizeof(init.st));
	init.faults = faults ? *faults : (struct pdfu_initiator_faults){0};

	err = init.src->open(&init.st.size, init.version);
	if (err || init.st.size == 0) {
		k_mutex_unlock(&pdfu_lock);
		return -ENOENT;
	}

	init.started_ms = k_uptime_get();
	init.awaiting = false;
	init.st.state = PDFU_INIT_GET_FW_ID;
	pdfu_next(0);

	k_mutex_unlock(&pdfu_lock);

	LOG_INF("pushing %u bytes, v%u.%u.%u.%u", init.st.size, init.version[0], init.version[1],
		init.version[2], init.version[3]);

	return 0;
}

void pdfu_initiator_abort(void)
{
	k_mutex_lock(&pdfu_lock, K_FOREVER);
	if (pdfu_running()) {
		pdfu_finish(PDFU_INIT_ABORTED, NULL);
	}
	k_mutex_unlock(&pdfu_lock);
}

void pdfu_initiator_status(struct pdfu_initiator_status *out)
{
	k_mutex_lock(&pdfu_lock, K_FOREVER);
	*out = init.st;
	if (pdfu_running()) {
		out->elapsed_ms = (uint32_t)(k_uptime_get() - init.started_ms);
	}
	k_mutex_unlock(&pdfu_lock);
}

int pdfu_initiator_init(const struct device *port, const struct pdfu_image_src *src)
{
	if (port == NULL || src == NULL || src->open == NULL || src->read == NULL) {
		return -EINVAL;
	}

	init.port = port;
	init.src = src;
	init.st.state = PDFU_INIT_IDLE;

	LOG_INF("PDFU initiator ready on %s", port->name);

	return 0;
}
