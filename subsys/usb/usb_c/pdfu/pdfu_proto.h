/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * PDFU wire format shared by the responder and the initiator: USB PD Firmware
 * Update Specification, Revision 1.0, sections 5.2 and 5.3.
 */

#ifndef ZEPHYR_SUBSYS_USB_USB_C_PDFU_PROTO_H_
#define ZEPHYR_SUBSYS_USB_USB_C_PDFU_PROTO_H_

#include <zephyr/drivers/usb_c/usbc_pd.h>
#include <zephyr/sys/util.h>

/* Table 5-2 */
#define PDFU_PROTOCOL_V1_0 0x01

/* Table 5-3, Requests */
#define PDFU_REQ_GET_FW_ID  0x81
#define PDFU_REQ_INITIATE   0x82
#define PDFU_REQ_DATA       0x83
#define PDFU_REQ_DATA_NR    0x84
#define PDFU_REQ_VALIDATE   0x85
#define PDFU_REQ_ABORT      0x86
#define PDFU_REQ_DATA_PAUSE 0x87
#define PDFU_REQ_VENDOR     0xFF

/* Table 5-16, Responses */
#define PDFU_RSP_GET_FW_ID  0x01
#define PDFU_RSP_INITIATE   0x02
#define PDFU_RSP_DATA       0x03
#define PDFU_RSP_VALIDATE   0x05
#define PDFU_RSP_DATA_PAUSE 0x07
#define PDFU_RSP_VENDOR     0x7F

/* Table 5-29, Status */
#define PDFU_OK                     0x00
#define PDFU_ERR_TARGET             0x01
#define PDFU_ERR_FILE               0x02
#define PDFU_ERR_WRITE              0x03
#define PDFU_ERR_ADDRESS            0x08
#define PDFU_ERR_NOTDONE            0x09
#define PDFU_ERR_UNKNOWN            0x0E
#define PDFU_ERR_UNEXPECTED_REQUEST 0x82
#define PDFU_ERR_REJECT_PAUSE       0x83

/* A Data Block is always 256 bytes except the last one, section 5.2.3. */
#define PDFU_DATA_BLOCK_LEN 256

/*
 * WaitTime = 255: the responder cannot continue (Tables 5-20, 5-22 and 5-24),
 * or, answering the Data Block that ends the image, needs no more data
 * (section 4.1.4.2).
 */
#define PDFU_WAIT_STOP 255

/* Table 5-24, Flags */
#define PDFU_VALIDATE_FLAG_OK BIT(0)

/* Table 6-1 */
#define PDFU_ENUMERATE_RESEND   10
#define PDFU_RECONFIGURE_RESEND 3
#define PDFU_DATA_RESEND        3
#define PDFU_VALIDATE_RESEND    3

/* Largest Request, PDFU_DATA: 2 header + 2 index + one Data Block */
#define PDFU_MAX_REQ_LEN (2 + 2 + PDFU_DATA_BLOCK_LEN)
/* Largest Response either role exchanges: GET_FW_ID, 2 header + 20 payload */
#define PDFU_MAX_RSP_LEN 22

/*
 * tPDFUResponseRcvd and tPDFUNextRequestRcvd for Chunked messages, Tables
 * 5-30 and 5-31: 30 ms for each chunk of the message sent and of the one
 * expected back.
 */
#define PDFU_ROUND_TRIP_MS(out_len, in_len)                                                        \
	(30 * (DIV_ROUND_UP(out_len, PD_MAX_EXTENDED_MSG_CHUNK_LEN) +                              \
	       DIV_ROUND_UP(in_len, PD_MAX_EXTENDED_MSG_CHUNK_LEN)))

#endif /* ZEPHYR_SUBSYS_USB_USB_C_PDFU_PROTO_H_ */
