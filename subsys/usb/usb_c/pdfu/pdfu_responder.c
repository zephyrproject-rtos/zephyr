/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * PDFU Responder. Message numbering, payload layouts and the phase matrix
 * are from the USB PD Firmware Update Specification, Revision 1.0, sections
 * 5.2, 5.3 and Table 5-32; the Responder's timeouts and resends from
 * section 4.1.
 */

#include <zephyr/usb_c/pdfu.h>

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb_c/usbc.h>

#include "pdfu_proto.h"

LOG_MODULE_REGISTER(usbc_pdfu, CONFIG_USBC_PDFU_LOG_LEVEL);

/* Payload lengths, Tables 5-18, 5-20, 5-22, 5-24 and 5-28 */
#define PDFU_GET_FW_ID_RSP_LEN 20
#define PDFU_INITIATE_RSP_LEN  5
#define PDFU_DATA_RSP_LEN      5
#define PDFU_VALIDATE_RSP_LEN  3
#define PDFU_VENDOR_RSP_LEN    3

/* tPDFUNextRequestRcvd after a Response that a PDFU_DATA Request follows */
#define PDFU_DATA_WAIT_MS     PDFU_ROUND_TRIP_MS(2 + PDFU_DATA_RSP_LEN, PDFU_MAX_REQ_LEN)
/* tPDFUNextRequestRcvd after the PDFU_DATA Response that ends the transfer */
#define PDFU_VALIDATE_WAIT_MS PDFU_ROUND_TRIP_MS(2 + PDFU_DATA_RSP_LEN, 2)
/*
 * After the PDFU_VALIDATE Response saying the image validated, if it could
 * not be sent: long enough for all the Initiator's PDFU_VALIDATE retries.
 */
#define PDFU_VALIDATED_WAIT_MS                                                                     \
	((PDFU_VALIDATE_RESEND + 1) * PDFU_ROUND_TRIP_MS(2, 2 + PDFU_VALIDATE_RSP_LEN))

static void pdfu_timeout_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(pdfu_timeout_work, pdfu_timeout_work_cb);
static void pdfu_manifest_work_cb(struct k_work *work);
static K_WORK_DEFINE(pdfu_manifest_work, pdfu_manifest_work_cb);

/*
 * Requests and outcomes arrive on the USB-C stack thread, timeouts and
 * manifestation run on the system workqueue.
 */
static K_MUTEX_DEFINE(pdfu_lock);

static struct {
	const struct device *port;
	const struct pdfu_ops *ops;
	enum pdfu_phase phase;
	uint32_t bytes;
	uint32_t max_image_size;
	/** Next Data Block index we expect */
	uint16_t next_block;
	/** Index of the Data Block that ended the transfer */
	uint16_t final_block;
	/** The image validated; its PDFU_VALIDATE Response is in rsp */
	bool validated;
	/** ops->manifest() is running; Requests are dropped meanwhile */
	bool manifesting;

	/** The last Response, kept to be resent */
	uint8_t rsp[PDFU_MAX_RSP_LEN];
	uint32_t rsp_len;
	/** rsp says the image validated; sending it starts manifestation */
	bool rsp_activates;
	/** rsp found the Protocol Layer busy and is to be sent once it is free */
	bool rsp_pending;
	/** One of our Responses is in the Protocol Layer, awaiting its outcome */
	bool in_flight;
	/** ... and it is one that starts manifestation once sent */
	bool in_flight_activates;

	/** Next Request timeout, 0 when not waiting for one */
	uint32_t wait_ms;
	k_timepoint_t deadline;
	/** Times rsp is resent before giving up on the Initiator */
	uint8_t resends;
} pdfu;

const char *pdfu_phase_name(enum pdfu_phase phase)
{
	switch (phase) {
	case PDFU_PHASE_ENUMERATION:
		return "enumeration";
	case PDFU_PHASE_RECONFIGURATION:
		return "reconfiguration";
	case PDFU_PHASE_TRANSFER:
		return "transfer";
	case PDFU_PHASE_VALIDATION:
		return "validation";
	case PDFU_PHASE_MANIFESTATION:
		return "manifestation";
	default:
		return "?";
	}
}

enum pdfu_phase pdfu_responder_phase(void)
{
	return pdfu.phase;
}

uint32_t pdfu_responder_bytes(void)
{
	return pdfu.bytes;
}

/** Wait for the next Request, resending rsp up to @p resends times. */
static void pdfu_arm(uint32_t ms, uint8_t resends)
{
	pdfu.wait_ms = ms;
	pdfu.resends = resends;
	pdfu.deadline = sys_timepoint_calc(K_MSEC(ms));
	k_work_reschedule(&pdfu_timeout_work, K_MSEC(ms));
}

static void pdfu_disarm(void)
{
	pdfu.wait_ms = 0;
	(void)k_work_cancel_delayable(&pdfu_timeout_work);
}

static void pdfu_enumerate(void)
{
	pdfu_disarm();
	pdfu.phase = PDFU_PHASE_ENUMERATION;
	pdfu.bytes = 0;
	pdfu.next_block = 0;
	pdfu.validated = false;
	pdfu.rsp_activates = false;
	pdfu.in_flight_activates = false;
}

/**
 * Exit the PDFU Flow and re-enter it at the Enumeration Phase, discarding
 * any partial or unmanifested image.
 */
static void pdfu_reset(const char *why)
{
	if (pdfu.phase != PDFU_PHASE_ENUMERATION) {
		LOG_INF("reset from %s: %s", pdfu_phase_name(pdfu.phase), why);
		if (pdfu.ops->abort != NULL) {
			pdfu.ops->abort();
		}
	}

	pdfu_enumerate();
}

/**
 * Hand rsp to the Protocol Layer, or hold it until our previous Response
 * or someone else's message has left.
 */
static void pdfu_transmit(void)
{
	int err;

	if (pdfu.in_flight) {
		pdfu.rsp_pending = true;
		return;
	}

	err = usbc_send_ext_msg(pdfu.port, PD_EXT_FIRMWARE_UPDATE_RESPONSE, pdfu.rsp, pdfu.rsp_len);
	if (err == 0) {
		pdfu.in_flight = true;
		pdfu.in_flight_activates = pdfu.rsp_activates;
		pdfu.rsp_pending = false;
	} else if (err == -EBUSY) {
		pdfu.rsp_pending = true;
	} else {
		/* Left to the Initiator's retries and our timeouts */
		LOG_ERR("send of response %02x failed (%d)", pdfu.rsp[1], err);
		pdfu.rsp_pending = false;
	}
}

/** Make a Response the one to send, and to resend if need be. */
static void pdfu_set_rsp(uint8_t msg_type, const uint8_t *payload, uint32_t payload_len)
{
	__ASSERT_NO_MSG(payload_len + 2 <= sizeof(pdfu.rsp));

	pdfu.rsp[0] = PDFU_PROTOCOL_V1_0;
	pdfu.rsp[1] = msg_type;
	memcpy(&pdfu.rsp[2], payload, payload_len);
	pdfu.rsp_len = payload_len + 2;
	pdfu.rsp_activates = false;
}

static void pdfu_respond(uint8_t msg_type, const uint8_t *payload, uint32_t payload_len)
{
	pdfu_set_rsp(msg_type, payload, payload_len);
	pdfu_transmit();
}

/** Send rsp again, unless it is already on its way. */
static void pdfu_respond_again(void)
{
	if (!pdfu.in_flight && !pdfu.rsp_pending) {
		pdfu_transmit();
	}
}

/**
 * Respond with an error status. Where the Response has a WaitTime, it is 255:
 * the Initiator is not to retry.
 */
static void pdfu_respond_error(uint8_t rsp_type, uint8_t status)
{
	uint8_t p[PDFU_GET_FW_ID_RSP_LEN] = {0};
	uint32_t len;

	p[0] = status;

	switch (rsp_type) {
	case PDFU_RSP_GET_FW_ID:
		len = PDFU_GET_FW_ID_RSP_LEN;
		break;
	case PDFU_RSP_INITIATE:
		p[1] = PDFU_WAIT_STOP;
		len = PDFU_INITIATE_RSP_LEN;
		break;
	case PDFU_RSP_DATA:
		p[1] = PDFU_WAIT_STOP;
		len = PDFU_DATA_RSP_LEN;
		break;
	case PDFU_RSP_VALIDATE:
		p[1] = PDFU_WAIT_STOP;
		len = PDFU_VALIDATE_RSP_LEN;
		break;
	default:
		/* PDFU_DATA_PAUSE, and Responses to Reserved Requests */
		len = 1;
		break;
	}

	pdfu_respond(rsp_type, p, len);
}

/**
 * Table 5-32 "notify as unexpected": respond errUNEXPECTED_REQUEST, then,
 * section 5.7, exit the PDFU Flow and re-enter it at Enumeration.
 */
static void pdfu_unexpected(uint8_t req_type)
{
	LOG_WRN("unexpected request %02x in %s phase", req_type, pdfu_phase_name(pdfu.phase));
	/* Table 5-3: a Response's MessageType is its Request's with bit 7 clear */
	pdfu_respond_error(req_type & 0x7F, PDFU_ERR_UNEXPECTED_REQUEST);
	pdfu_reset("unexpected request");
}

static void pdfu_handle_get_fw_id(void)
{
	struct pdfu_fw_id id = {0};
	uint8_t p[PDFU_GET_FW_ID_RSP_LEN] = {0};

	pdfu.ops->get_fw_id(&id);

	p[0] = PDFU_OK;
	sys_put_le16(id.vid, &p[1]);
	sys_put_le16(id.pid, &p[3]);
	p[5] = id.hw_version;
	p[6] = id.si_version;
	sys_put_le16(id.fw_version[0], &p[7]);
	sys_put_le16(id.fw_version[1], &p[9]);
	sys_put_le16(id.fw_version[2], &p[11]);
	sys_put_le16(id.fw_version[3], &p[13]);
	p[15] = id.image_bank;
	memcpy(&p[16], id.flags, sizeof(id.flags));

	LOG_INF("GET_FW_ID: v%u.%u.%u.%u, image bank %u", id.fw_version[0], id.fw_version[1],
		id.fw_version[2], id.fw_version[3], id.image_bank);

	pdfu_respond(PDFU_RSP_GET_FW_ID, p, sizeof(p));
}

static void pdfu_handle_initiate(const uint8_t *data, uint32_t len)
{
	uint16_t offered[4] = {0};
	uint8_t p[PDFU_INITIATE_RSP_LEN] = {0};
	uint32_t max_size = 0;
	int status;

	if (len < 8) {
		LOG_WRN("PDFU_INITIATE payload short (%u)", len);
		pdfu_respond_error(PDFU_RSP_INITIATE, PDFU_ERR_UNKNOWN);
		pdfu_reset("short PDFU_INITIATE");
		return;
	}

	for (int i = 0; i < 4; i++) {
		offered[i] = sys_get_le16(&data[i * 2]);
	}

	status = pdfu.ops->begin(offered, &max_size);
	if (status != 0) {
		LOG_WRN("PDFU_INITIATE refused, status %02x", status);
		pdfu_respond_error(PDFU_RSP_INITIATE, status);
		pdfu_reset("PDFU_INITIATE refused");
		return;
	}

	pdfu.max_image_size = max_size;
	pdfu.bytes = 0;
	pdfu.next_block = 0;
	pdfu.phase = PDFU_PHASE_RECONFIGURATION;

	p[0] = PDFU_OK;
	/* Ready immediately; nothing to reconfigure before receiving data. */
	p[1] = 0;
	p[2] = max_size & 0xff;
	p[3] = (max_size >> 8) & 0xff;
	p[4] = (max_size >> 16) & 0x0f;

	LOG_INF("PDFU_INITIATE accepted: v%u.%u.%u.%u, max image %u bytes", offered[0], offered[1],
		offered[2], offered[3], max_size);

	pdfu_respond(PDFU_RSP_INITIATE, p, sizeof(p));
	/* Section 4.1.3.2: resent DataResend times while no PDFU_DATA comes */
	pdfu_arm(PDFU_DATA_WAIT_MS, PDFU_DATA_RESEND);
}

/**
 * Fill rsp with a successful PDFU_DATA Response for where the transfer
 * stands, and wait for the Request that follows it.
 *
 * @param send false for PDFU_DATA_NR, which is never answered. The Response
 *	       is still kept, to resend if the Initiator goes quiet.
 */
static void pdfu_data_ok(bool send)
{
	uint8_t p[PDFU_DATA_RSP_LEN] = {0};

	p[0] = PDFU_OK;

	if (pdfu.phase == PDFU_PHASE_VALIDATION) {
		/*
		 * Table 4-2 and section 4.1.4.2: no more data is needed, the
		 * Initiator moves on to validation.
		 */
		p[1] = PDFU_WAIT_STOP;
	} else {
		/*
		 * Ready immediately. The write already happened inline, inside
		 * the 27 ms tPDFUResponseSent budget, which is why struct
		 * pdfu_ops asks for writes that return promptly. NumDataNR is
		 * 0: every block is acknowledged.
		 */
		p[1] = 0;
		sys_put_le16(pdfu.next_block, &p[3]);
	}

	pdfu_set_rsp(PDFU_RSP_DATA, p, sizeof(p));
	if (send) {
		pdfu_transmit();
	}

	/* Sections 4.1.4.2 and 4.1.5.2 */
	if (pdfu.phase == PDFU_PHASE_VALIDATION) {
		pdfu_arm(PDFU_VALIDATE_WAIT_MS, PDFU_VALIDATE_RESEND);
	} else {
		pdfu_arm(PDFU_DATA_WAIT_MS, PDFU_DATA_RESEND);
	}
}

/** End the update over a Data Block, answering it if it is a PDFU_DATA. */
static void pdfu_data_fail(bool respond, uint8_t status, const char *why)
{
	if (respond) {
		pdfu_respond_error(PDFU_RSP_DATA, status);
	}
	pdfu_reset(why);
}

/**
 * @param respond false for PDFU_DATA_NR, which the initiator does not expect
 *		  a Response to.
 */
static void pdfu_handle_data(const uint8_t *data, uint32_t len, bool respond)
{
	uint16_t index;
	uint32_t block_len;
	int status;

	if (len < 2) {
		LOG_WRN("PDFU_DATA payload short (%u)", len);
		pdfu_data_fail(respond, PDFU_ERR_UNKNOWN, "short PDFU_DATA");
		return;
	}

	index = sys_get_le16(data);
	block_len = len - 2;

	if (pdfu.phase == PDFU_PHASE_VALIDATION) {
		/*
		 * The block that ended the transfer, again: its Response was
		 * lost and the Initiator is asking a second time. Table 5-32
		 * calls PDFU_DATA unexpected in this phase, but resending the
		 * Response costs nothing, and the Initiator's retry and our
		 * own resend of the Response can cross on the wire.
		 */
		if (index == pdfu.final_block && !pdfu.validated) {
			LOG_WRN("final data block %u repeated, acknowledging again", index);
			pdfu_respond_again();
		} else {
			pdfu_unexpected(PDFU_REQ_DATA);
		}
		return;
	}

	/* Table 5-32: the first PDFU_DATA after reconfiguration starts Transfer */
	pdfu.phase = PDFU_PHASE_TRANSFER;

	if (block_len > PDFU_DATA_BLOCK_LEN) {
		LOG_ERR("data block %u is %u bytes", index, block_len);
		pdfu_data_fail(respond, PDFU_ERR_ADDRESS, "oversized data block");
		return;
	}

	/*
	 * PDFU_DATA and PDFU_DATA_NR are not retried when GoodCRC is missed
	 * (section 4.1.4.2), so a block can go missing, or arrive twice when
	 * a Response is lost. Neither is written. The Response names the block
	 * we need next, and the Initiator continues from there (Table 5-22).
	 */
	if (index != pdfu.next_block) {
		LOG_WRN("data block %u arrived, expected %u", index, pdfu.next_block);
		if (respond) {
			pdfu_data_ok(true);
		}
		return;
	}

	if (pdfu.bytes + block_len > pdfu.max_image_size) {
		LOG_ERR("data block %u would overrun the image", index);
		pdfu_data_fail(respond, PDFU_ERR_ADDRESS, "image too large");
		return;
	}

	if (block_len > 0) {
		status = pdfu.ops->write(pdfu.bytes, &data[2], block_len);
		if (status != 0) {
			LOG_ERR("write of block %u failed, status %02x", index, status);
			pdfu_data_fail(respond, status, "write failed");
			return;
		}

		pdfu.bytes += block_len;
		pdfu.next_block = index + 1;
	}

	/*
	 * A short block ends the transfer, and so does a zero length block,
	 * which an image that is a whole number of blocks ends with.
	 */
	if (block_len < PDFU_DATA_BLOCK_LEN) {
		if (pdfu.bytes == 0) {
			pdfu_data_fail(respond, PDFU_ERR_NOTDONE, "no data");
			return;
		}

		LOG_INF("transfer complete, %u bytes in %u blocks", pdfu.bytes, pdfu.next_block);
		pdfu.phase = PDFU_PHASE_VALIDATION;
		pdfu.final_block = index;
	}

	pdfu_data_ok(respond);
}

static void pdfu_handle_validate(void)
{
	uint8_t p[PDFU_VALIDATE_RSP_LEN] = {0};
	int status;

	if (pdfu.validated) {
		/* Asked again: the Response is on its way, or was not sent. */
		pdfu_respond_again();
		pdfu_arm(PDFU_VALIDATED_WAIT_MS, 0);
		return;
	}

	status = pdfu.ops->validate(pdfu.bytes);

	/* Table 5-24: WaitTime 0, validation is complete; Flags give the result */
	p[0] = (status == 0) ? PDFU_OK : status;
	p[1] = 0;
	p[2] = (status == 0) ? PDFU_VALIDATE_FLAG_OK : 0;

	if (status != 0) {
		LOG_ERR("validation failed, status %02x", status);
		pdfu_respond(PDFU_RSP_VALIDATE, p, sizeof(p));
		pdfu_reset("validation failed");
		return;
	}

	LOG_INF("validated %u bytes, manifesting once the response is sent", pdfu.bytes);
	pdfu.validated = true;
	pdfu_set_rsp(PDFU_RSP_VALIDATE, p, sizeof(p));
	pdfu.rsp_activates = true;
	pdfu_transmit();

	/*
	 * Sent here or from pdfu_responder_notify(), both on the stack thread,
	 * where the Protocol Layer reports a message's outcome as soon as it
	 * frees the slot. So the next outcome after this Response is accepted
	 * is this Response's. A Response accepted on another thread could
	 * take the outcome of a message that left just before it.
	 */
	pdfu_arm(PDFU_VALIDATED_WAIT_MS, 0);
}

static void pdfu_manifest_work_cb(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&pdfu_lock, K_FOREVER);
	if (pdfu.phase != PDFU_PHASE_MANIFESTATION) {
		k_mutex_unlock(&pdfu_lock);
		return;
	}
	pdfu.manifesting = true;
	k_mutex_unlock(&pdfu_lock);

	if (pdfu.ops->manifest != NULL) {
		pdfu.ops->manifest();
	}

	/* Still here: section 4.1.6.2, re-enter the PDFU Flow at Enumeration */
	k_mutex_lock(&pdfu_lock, K_FOREVER);
	LOG_INF("manifested, back to enumeration");
	pdfu.manifesting = false;
	pdfu_enumerate();
	k_mutex_unlock(&pdfu_lock);
}

static void pdfu_timeout_work_cb(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	/* Disarmed, or armed again, while this was waiting for the lock */
	if (pdfu.wait_ms == 0 || !sys_timepoint_expired(pdfu.deadline)) {
		goto out;
	}

	/* The Response has not left yet, so nothing can have answered it */
	if (pdfu.in_flight || pdfu.rsp_pending) {
		pdfu_arm(pdfu.wait_ms, pdfu.resends);
		goto out;
	}

	if (pdfu.resends == 0) {
		pdfu_reset("no request from the initiator");
		goto out;
	}

	LOG_WRN("no request in %u ms, resending response %02x", pdfu.wait_ms, pdfu.rsp[1]);
	pdfu_transmit();
	pdfu_arm(pdfu.wait_ms, pdfu.resends - 1);

out:
	k_mutex_unlock(&pdfu_lock);
}

void pdfu_responder_notify(const struct device *port, enum usbc_policy_notify_t notify)
{
	if (notify != EXT_MSG_SENT && notify != EXT_MSG_NOT_SENT) {
		return;
	}

	if (pdfu.ops == NULL || port != pdfu.port) {
		return;
	}

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	if (pdfu.in_flight) {
		pdfu.in_flight = false;

		if (notify == EXT_MSG_NOT_SENT) {
			LOG_WRN("response not sent");
		} else if (pdfu.in_flight_activates && pdfu.phase == PDFU_PHASE_VALIDATION) {
			LOG_INF("entering manifestation");
			pdfu_disarm();
			pdfu.phase = PDFU_PHASE_MANIFESTATION;
			k_work_submit(&pdfu_manifest_work);
		}

		pdfu.in_flight_activates = false;
	}

	/* The Protocol Layer is free, whichever message just left it */
	if (pdfu.rsp_pending) {
		pdfu_transmit();
	}

	k_mutex_unlock(&pdfu_lock);
}

static void pdfu_dispatch(uint8_t msg_type, const uint8_t *data, uint32_t len)
{
	/* Table 5-32, by phase. */
	switch (msg_type) {
	case PDFU_REQ_GET_FW_ID:
		if (pdfu.phase == PDFU_PHASE_ENUMERATION) {
			pdfu_handle_get_fw_id();
		} else {
			pdfu_unexpected(PDFU_REQ_GET_FW_ID);
		}
		break;

	case PDFU_REQ_INITIATE:
		/*
		 * Valid in Enumeration, and again in Reconfiguration when the
		 * Initiator missed the Response. Transfer starts with the first
		 * PDFU_DATA, after which it is unexpected.
		 */
		if (pdfu.phase == PDFU_PHASE_ENUMERATION ||
		    pdfu.phase == PDFU_PHASE_RECONFIGURATION) {
			pdfu_handle_initiate(data, len);
		} else {
			pdfu_unexpected(PDFU_REQ_INITIATE);
		}
		break;

	case PDFU_REQ_DATA:
		/*
		 * Reconfiguration is instantaneous for us, so the first
		 * PDFU_DATA is treated as the start of the Transfer Phase.
		 */
		if (pdfu.phase == PDFU_PHASE_RECONFIGURATION || pdfu.phase == PDFU_PHASE_TRANSFER ||
		    pdfu.phase == PDFU_PHASE_VALIDATION) {
			pdfu_handle_data(data, len, true);
		} else {
			pdfu_unexpected(PDFU_REQ_DATA);
		}
		break;

	case PDFU_REQ_DATA_NR:
		/* Ignored outside Transfer, never answered. */
		if (pdfu.phase == PDFU_PHASE_TRANSFER) {
			pdfu_handle_data(data, len, false);
		}
		break;

	case PDFU_REQ_VALIDATE:
		/*
		 * The Initiator ends a transfer with a short or empty block,
		 * which takes us to Validation. Some go straight from the last
		 * full block to PDFU_VALIDATE instead. The Initiator knows
		 * where the image ends, so take its word for it.
		 */
		if (pdfu.phase == PDFU_PHASE_TRANSFER && pdfu.bytes > 0) {
			LOG_INF("transfer complete, %u bytes in %u blocks", pdfu.bytes,
				pdfu.next_block);
			pdfu.phase = PDFU_PHASE_VALIDATION;
		}

		if (pdfu.phase == PDFU_PHASE_VALIDATION) {
			pdfu_handle_validate();
		} else {
			pdfu_unexpected(PDFU_REQ_VALIDATE);
		}
		break;

	case PDFU_REQ_ABORT:
		/* Expected in every phase and never answered. */
		pdfu.rsp_pending = false;
		pdfu_reset("initiator aborted");
		break;

	case PDFU_REQ_DATA_PAUSE:
		if (pdfu.phase != PDFU_PHASE_TRANSFER) {
			/* Ignored outside Transfer. */
			break;
		}

		/*
		 * Pausing is refused. Honouring it would mean holding a
		 * half-written image open across an unbounded gap, and the
		 * initiator can simply restart instead. Section 4.1.4: the
		 * partial image is discarded.
		 */
		pdfu_respond_error(PDFU_RSP_DATA_PAUSE, PDFU_ERR_REJECT_PAUSE);
		pdfu_reset("pause refused");
		break;

	case PDFU_REQ_VENDOR: {
		/*
		 * No vendor requests are defined, whatever the VID: Table 5-32,
		 * notify as unexpected, with the VID from the Request.
		 */
		uint8_t p[PDFU_VENDOR_RSP_LEN] = {PDFU_ERR_UNEXPECTED_REQUEST};

		if (len >= 2) {
			p[1] = data[0];
			p[2] = data[1];
		}
		LOG_WRN("vendor request for VID %04x", sys_get_le16(&p[1]));
		pdfu_respond(PDFU_RSP_VENDOR, p, sizeof(p));
		pdfu_reset("vendor request");
		break;
	}

	default:
		/* Reserved: section 5.7 */
		pdfu_unexpected(msg_type);
		break;
	}
}

bool pdfu_responder_msg(const struct device *port, enum pd_ext_msg_type type, const uint8_t *data,
			uint32_t len)
{
	if (pdfu.ops == NULL || port != pdfu.port) {
		return false;
	}

	if (type != PD_EXT_FIRMWARE_UPDATE_REQUEST) {
		return false;
	}

	if (len < 2) {
		LOG_WRN("runt PDFU message (%u bytes)", len);
		return true;
	}

	if (data[0] != PDFU_PROTOCOL_V1_0) {
		LOG_WRN("unsupported PDFU protocol version %02x", data[0]);
		return true;
	}

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	if (pdfu.manifesting) {
		LOG_WRN("request %02x dropped while manifesting", data[1]);
	} else {
		pdfu_dispatch(data[1], &data[2], len - 2);
	}

	k_mutex_unlock(&pdfu_lock);

	return true;
}

int pdfu_responder_init(const struct device *port, const struct pdfu_ops *ops)
{
	if (port == NULL || ops == NULL || ops->get_fw_id == NULL || ops->begin == NULL ||
	    ops->write == NULL || ops->validate == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&pdfu_lock, K_FOREVER);

	pdfu.port = port;
	pdfu.ops = ops;
	pdfu.rsp_pending = false;
	pdfu.in_flight = false;
	pdfu_enumerate();

	k_mutex_unlock(&pdfu_lock);

	LOG_INF("PDFU responder ready on %s", port->name);

	return 0;
}
