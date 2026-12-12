/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief USB PD Firmware Update Responder
 * @ingroup usbc_pdfu_responder
 */

#ifndef ZEPHYR_INCLUDE_USB_C_PDFU_H_
#define ZEPHYR_INCLUDE_USB_C_PDFU_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/usb_c/usbc_pd.h>
#include <zephyr/usb_c/usbc.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief USB PD Firmware Update Responder
 * @defgroup usbc_pdfu_responder USB PD Firmware Update Responder
 * @ingroup _usbc_device_api
 * @since 4.6
 * @version 0.1.0
 *
 * Implements the PDFU Responder role from the USB Power Delivery Firmware
 * Update Specification, Revision 1.0 (15 September 2016). The protocol rides
 * on Firmware_Update_Request and Firmware_Update_Response Extended Messages;
 * this layer owns the phase state machine and message encoding, and calls out
 * to a backend for anything that touches storage.
 * @{
 */

/** Firmware update phases, specification section 2.3. */
enum pdfu_phase {
	/** No update in progress; GET_FW_ID is answered here */
	PDFU_PHASE_ENUMERATION,
	/** PDFU_INITIATE accepted; waiting for the first Data Block */
	PDFU_PHASE_RECONFIGURATION,
	/** Receiving Data Blocks */
	PDFU_PHASE_TRANSFER,
	/** The image is complete, and PDFU_VALIDATE has it checked */
	PDFU_PHASE_VALIDATION,
	/** The image validated, and pdfu_ops::manifest is activating it */
	PDFU_PHASE_MANIFESTATION,
};

/** Identity reported in a GET_FW_ID Response, specification Table 5-18. */
struct pdfu_fw_id {
	/** USB Vendor ID */
	uint16_t vid;
	/** USB Product ID */
	uint16_t pid;
	/** Bits 7:4 major, 3:0 minor */
	uint8_t hw_version;
	/** Bits 7:4 silicon base version */
	uint8_t si_version;
	/** Four version components, most significant first */
	uint16_t fw_version[4];
	/** Image bank the responder wants firmware for */
	uint8_t image_bank;
	/**
	 * Flags1 to Flags4, sent as given: what the update supports and what
	 * completing it takes, such as staying functional during the transfer
	 * or needing a power cycle to finish.
	 */
	uint8_t flags[4];
};

/**
 * Backend the responder drives. Everything that touches storage or identity
 * lives here so the protocol layer stays portable.
 *
 * The calls answering a Request are made from the USB-C stack thread and must
 * return promptly: the specification allows 27 ms (tPDFUResponseSent)
 * between the end of a Request and the start of its Response. The responder
 * never makes two calls at once.
 */
struct pdfu_ops {
	/** Fill in the identity reported by GET_FW_ID. */
	void (*get_fw_id)(struct pdfu_fw_id *id);

	/**
	 * Prepare to receive an image of unknown length.
	 *
	 * @param fw_version version the initiator is offering
	 * @param max_image_size set to the largest image that will fit
	 *
	 * @return 0 to accept, or a PDFU status code to refuse
	 */
	int (*begin)(const uint16_t fw_version[4], uint32_t *max_image_size);

	/**
	 * Append a data block.
	 *
	 * @return 0 on success, or a PDFU status code
	 */
	int (*write)(uint32_t offset, const uint8_t *data, uint32_t len);

	/**
	 * Check the image just received.
	 *
	 * @return 0 if it looks valid, or a PDFU status code
	 */
	int (*validate)(uint32_t total_len);

	/**
	 * Discard the image being received, or one that validated but was not
	 * manifested. Called from the USB-C stack thread, or from the system
	 * workqueue when the initiator stops sending Requests.
	 */
	void (*abort)(void);

	/**
	 * Activate the new image, once the PDFU_VALIDATE Response saying it
	 * validated has been sent. Called from the system workqueue. Does not
	 * return if it reboots. Requests that arrive meanwhile are dropped, and
	 * once it returns, the responder is back in the Enumeration Phase.
	 */
	void (*manifest)(void);
};

/**
 * Bind the responder to a USB-C port. There is one responder; binding it
 * again moves it.
 *
 * @return 0 on success, negative errno otherwise.
 */
int pdfu_responder_init(const struct device *port, const struct pdfu_ops *ops);

/**
 * Tell the responder the outcome of an Extended Message sent on its port.
 *
 * The DPM calls this from its policy_cb_notify_t callback with every
 * EXT_MSG_SENT and EXT_MSG_NOT_SENT, whoever sent the message. The responder
 * activates an image only once the Response saying it validated has been
 * sent, and sends a Response that found the Protocol Layer busy once it is
 * free, so without them an update never completes. Other values are ignored.
 */
void pdfu_responder_notify(const struct device *port, enum usbc_policy_notify_t notify);

/**
 * Offer a received Extended Message to the responder.
 *
 * The DPM calls this from its policy_cb_ext_msg_received_t callback. Like
 * pdfu_responder_notify(), it must run on the port's USB-C stack thread,
 * where the Protocol Layer reports outcomes, so that the responder can tell
 * which outcome is for which of its Responses.
 *
 * @return true if the responder consumed it.
 */
bool pdfu_responder_msg(const struct device *port, enum pd_ext_msg_type type, const uint8_t *data,
			uint32_t len);

/** Current phase, for diagnostics. */
enum pdfu_phase pdfu_responder_phase(void);

/** Human-readable phase name. */
const char *pdfu_phase_name(enum pdfu_phase phase);

/** Bytes received during the current transfer. */
uint32_t pdfu_responder_bytes(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_USB_C_PDFU_H_ */
