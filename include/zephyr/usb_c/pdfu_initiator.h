/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief USB PD Firmware Update Initiator
 * @ingroup usbc_pdfu_initiator
 */

#ifndef ZEPHYR_INCLUDE_USB_C_PDFU_INITIATOR_H_
#define ZEPHYR_INCLUDE_USB_C_PDFU_INITIATOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/device.h>
#include <zephyr/drivers/usb_c/usbc_pd.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief USB PD Firmware Update Initiator
 * @defgroup usbc_pdfu_initiator USB PD Firmware Update Initiator
 * @ingroup _usbc_device_api
 * @since 4.6
 * @version 0.1.0
 *
 * The other end of the Responder: pushes an image to a PDFU Responder over
 * Firmware_Update_Request / Firmware_Update_Response Extended Messages, USB PD
 * Firmware Update Specification, Revision 1.0. Useful to a device that updates
 * the PD accessories it connects to, and for testing a responder.
 * @{
 */

/** Where the image comes from. */
struct pdfu_image_src {
	/**
	 * Describe the image now. Called once per push, so the image may
	 * change between pushes.
	 *
	 * @param size    total bytes to send
	 * @param version four version components announced in PDFU_INITIATE
	 *
	 * @return 0 if there is an image, negative errno otherwise.
	 */
	int (*open)(uint32_t *size, uint16_t version[4]);

	/** Read @p len bytes at @p offset. @return 0 or negative errno. */
	int (*read)(uint32_t offset, uint8_t *buf, uint32_t len);
};

/** Where a push is. */
enum pdfu_initiator_state {
	/** No push started since pdfu_initiator_init() */
	PDFU_INIT_IDLE,
	/** Asking for the Responder's identity (GET_FW_ID) */
	PDFU_INIT_GET_FW_ID,
	/** Offering the image (PDFU_INITIATE) */
	PDFU_INIT_INITIATE,
	/** Sending Data Blocks (PDFU_DATA) */
	PDFU_INIT_DATA,
	/** Asking the Responder to check the image (PDFU_VALIDATE) */
	PDFU_INIT_VALIDATE,
	/** Responder validated the image and is manifesting it */
	PDFU_INIT_DONE,
	/** Stopped by pdfu_initiator_abort() or the abort_after fault */
	PDFU_INIT_ABORTED,
	/** Failed; pdfu_initiator_status::error says why */
	PDFU_INIT_FAILED,
};

/** Progress of the current or last push, from pdfu_initiator_status(). */
struct pdfu_initiator_status {
	/** Where the push is */
	enum pdfu_initiator_state state;
	/** Image size in bytes */
	uint32_t size;
	/** Bytes the Responder has accepted */
	uint32_t bytes_sent;
	/** Data Blocks the Responder has accepted */
	uint16_t blocks_sent;
	/** Last PDFU status byte from the responder */
	uint8_t last_status;
	/** Responder's version from GET_FW_ID */
	uint16_t responder_version[4];
	/** Duration of the push so far, or of the finished push */
	uint32_t elapsed_ms;
	/** Why it failed, when it did */
	const char *error;
};

/** Faults to inject, for testing the responder's error paths. */
struct pdfu_initiator_faults {
	/** Send PDFU_ABORT once this many blocks are acknowledged; 0 = never */
	uint16_t abort_after;
	/** Flip a byte in this block, counted from 1; 0 = never */
	uint16_t corrupt_block;
};

/**
 * Bind the initiator to a USB-C port and an image source. There is one
 * initiator; binding it again moves it.
 *
 * @return 0 on success, negative errno otherwise.
 */
int pdfu_initiator_init(const struct device *port, const struct pdfu_image_src *src);

/**
 * Start pushing the image. Returns once the first request is queued; follow
 * progress with pdfu_initiator_status().
 *
 * @param faults NULL for a normal push
 *
 * @return 0 if started, -EBUSY if a push is running, -ENOENT if there is no
 *         image, negative errno otherwise.
 */
int pdfu_initiator_start(const struct pdfu_initiator_faults *faults);

/** Send PDFU_ABORT and stop. */
void pdfu_initiator_abort(void);

/**
 * Offer a received Extended Message to the initiator.
 *
 * Intended to be called from a `policy_cb_ext_msg_received_t` callback.
 *
 * @return true if the initiator consumed it.
 */
bool pdfu_initiator_msg(const struct device *port, enum pd_ext_msg_type type, const uint8_t *data,
			uint32_t len);

/**
 * Get the progress of the current or last push.
 *
 * @param out set to a snapshot; elapsed_ms is current while a push runs
 */
void pdfu_initiator_status(struct pdfu_initiator_status *out);

/**
 * Name a state, for logs and shells.
 *
 * @return a static string, "?" for an unknown state
 */
const char *pdfu_initiator_state_name(enum pdfu_initiator_state state);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_USB_C_PDFU_INITIATOR_H_ */
