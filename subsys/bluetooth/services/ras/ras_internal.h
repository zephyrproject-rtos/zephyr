/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Ranging Service (RAS) internal definitions.
 *
 * Wire constants, Control Point opcodes and response codes, and the codec types shared by
 * rrsp.c, rreq.c and ras_step_pair.c. Not part of the public API.
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_SERVICES_RAS_RAS_INTERNAL_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_SERVICES_RAS_RAS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/* RAS Features characteristic bits */
#define RAS_FEAT_REALTIME      BIT(0)
#define RAS_FEAT_RETRIEVE_LOST BIT(1)
#define RAS_FEAT_ABORT         BIT(2)
#define RAS_FEAT_FILTER        BIT(3)

/* ATT application error codes */
#define RAS_ATT_ERR_CCC_IMPROPERLY_CONFIGURED 0xFD
#define RAS_ATT_ERR_WRITE_REQUEST_REJECTED    0xFC

/* Control Point opcodes written by the client */
enum ras_cp_op {
	RAS_CP_GET_RANGING_DATA = 0x00,
	RAS_CP_ACK_RANGING_DATA = 0x01,
	RAS_CP_RETRIEVE_LOST_SEGMENTS = 0x02,
	RAS_CP_ABORT_OPERATION = 0x03,
	RAS_CP_SET_FILTER = 0x04,
};

/* Control Point opcodes sent by the server */
enum ras_cp_rsp_op {
	RAS_CP_RSP_COMPLETE_RANGING_DATA = 0x00,
	RAS_CP_RSP_COMPLETE_LOST_SEGMENT = 0x01,
	RAS_CP_RSP_CODE = 0x02,
};

/* Response Code values */
enum ras_rsp_code {
	RAS_RSP_SUCCESS = 0x01,
	RAS_RSP_OP_CODE_NOT_SUPPORTED = 0x02,
	RAS_RSP_INVALID_PARAMETER = 0x03,
	RAS_RSP_SUCCESS_PERSISTED = 0x04,
	RAS_RSP_ABORT_UNSUCCESSFUL = 0x05,
	RAS_RSP_PROCEDURE_NOT_COMPLETED = 0x06,
	RAS_RSP_SERVER_BUSY = 0x07,
	RAS_RSP_NO_RECORDS_FOUND = 0x08,
};

/* Length of the Control Point commands and responses used by this implementation */
#define RAS_CP_GET_LEN      3
#define RAS_CP_ACK_LEN      3
#define RAS_CP_ABORT_LEN    1
#define RAS_CP_COMPLETE_LEN 3
#define RAS_CP_RSP_CODE_LEN 2

/* Segmentation header */
#define RAS_SEG_FIRST         BIT(0)
#define RAS_SEG_LAST          BIT(1)
#define RAS_SEG_IDX_SHIFT     2
#define RAS_SEG_IDX_MASK      0x3F
#define RAS_SEG_HDR_LEN       1
/* Segment payload = ATT_MTU - 3 (ATT notification header) - 1 (segmentation header) */
#define RAS_SEG_OVERHEAD      4
/* Last Segment Index meaning all remaining segments */
#define RAS_SEG_IDX_REMAINING 0xFF

/* Reassembly */
#if defined(CONFIG_BT_RAS_RREQ_BUF_SIZE)
#define RAS_REASM_BUF_SIZE CONFIG_BT_RAS_RREQ_BUF_SIZE
#else
#define RAS_REASM_BUF_SIZE 5632
#endif
/* Segments in a full buffer at ATT_MTU 23 */
#define RAS_REASM_MAX_SEGS DIV_ROUND_UP(RAS_REASM_BUF_SIZE, 23 - RAS_SEG_OVERHEAD)

/* Ranging Data Body */
#define RAS_RANGING_HEADER_LEN     4
#define RAS_SUBEVENT_HEADER_LEN    8
/* Up to 32 CS Subevents per procedure, up to 256 CS Steps per procedure */
#define RAS_MAX_SUBEVENTS          32
#define RAS_MAX_STEPS              256
/* A single CS Subevent reports at most 160 steps */
#define RAS_MAX_STEPS_PER_SUBEVENT 160

#define RAS_RANGING_COUNTER_MASK 0x0FFF

/* Done status values */
#define RAS_RANGING_DONE_COMPLETE  0x0
#define RAS_RANGING_DONE_PARTIAL   0x1
#define RAS_RANGING_DONE_ABORTED   0xF
#define RAS_SUBEVENT_DONE_COMPLETE 0x0
#define RAS_SUBEVENT_DONE_ABORTED  0xF

/* Step_Mode byte: bits 0-1 mode, bit 7 aborted */
#define RAS_STEP_MODE_MASK   0x03
#define RAS_STEP_ABORTED_BIT BIT(7)

/* Maximum number of antenna paths */
#define RAS_MAX_ANTENNA_PATHS 4

/** Ranging Header, host representation. */
struct ras_ranging_header {
	/** Ranging Counter, lower 12 bits of the CS Procedure_Counter. */
	uint16_t ranging_counter;
	/** CS configuration ID, 0..3. */
	uint8_t config_id;
	/** Selected TX power in dBm. */
	int8_t selected_tx_power;
	/**
	 * Bits 0-3 "Previously used", sent as 0 and ignored on receive.
	 * Bits 4-7 are RFU.
	 */
	uint8_t previously_used;
};

/** Subevent Header, host representation. */
struct ras_subevent_header {
	uint16_t start_acl_conn_event;
	uint16_t freq_compensation;
	uint8_t ranging_done_status;
	uint8_t subevent_done_status;
	uint8_t ranging_abort_reason;
	uint8_t subevent_abort_reason;
	int8_t reference_power_level;
	uint8_t num_steps_reported;
};

/** Information needed to know the implicit length of the step data in a RAS body. */
struct ras_step_layout {
	/** The body was produced by the CS initiator. */
	bool producer_is_initiator;
	/** Mode 1 and 3 steps carry Packet_PCT1/PCT2. */
	bool rtt_sounding;
	/** Number of antenna paths, 1..4. Mode 2 and 3 steps carry n_ap + 1 tones. */
	uint8_t n_ap;
};

/** Append-only writer for a Ranging Data Body. Once an append fails, overflow stays set. */
struct ras_body_writer {
	uint8_t *buf;
	size_t cap;
	size_t len;
	bool overflow;
};

void ras_bw_init(struct ras_body_writer *w, uint8_t *buf, size_t cap);
int ras_bw_ranging_header(struct ras_body_writer *w, const struct ras_ranging_header *h);
int ras_bw_subevent_header(struct ras_body_writer *w, const struct ras_subevent_header *h);
int ras_bw_step(struct ras_body_writer *w, uint8_t step_mode_byte, const uint8_t *data,
		size_t data_len);

int ras_parse_ranging_header(const uint8_t *body, size_t len, struct ras_ranging_header *h);
int ras_parse_subevent_header(const uint8_t *p, size_t len, struct ras_subevent_header *h);
bool ras_subevent_header_valid(const struct ras_subevent_header *h);
uint8_t ras_abort_reason_sanitize(uint8_t reason);

/**
 * @brief Length of the step data for a step mode.
 *
 * @return Length in bytes, or -EINVAL for an invalid mode or antenna path count.
 */
int ras_step_data_len(const struct ras_step_layout *layout, uint8_t mode);

/**
 * @brief Called by ras_body_walk() for every step.
 *
 * @return 0 to continue, any other value stops the walk and is returned by ras_body_walk().
 */
typedef int (*ras_step_cb)(void *user_data, unsigned int subevent_idx,
			   const struct ras_subevent_header *sh, uint8_t mode, bool aborted,
			   const uint8_t *data, size_t len);

/**
 * @brief Walk a complete Ranging Data Body.
 *
 * @param rh Decoded Ranging Header, may be NULL.
 * @param cb Called for every step, may be NULL to only validate the body.
 *
 * @return 0 on success, -EINVAL if the body is malformed, or the value returned by @p cb.
 */
int ras_body_walk(const uint8_t *body, size_t len, const struct ras_step_layout *layout,
		  struct ras_ranging_header *rh, ras_step_cb cb, void *user_data);

/**
 * @brief Validate a Ranging Data Body and report whether any subevent is aborted.
 *
 * @param aborted Set to true if a Ranging Done Status or a Subevent Done Status is aborted.
 *
 * @return 0 on success, -EINVAL if the body is malformed.
 */
int ras_body_check(const uint8_t *body, size_t len, const struct ras_step_layout *layout,
		   bool *aborted);

/* Segmentation (server side) */
size_t ras_seg_count(size_t body_len, uint16_t att_mtu);
size_t ras_seg_build(const uint8_t *body, size_t body_len, uint16_t att_mtu, size_t pos,
		     uint8_t rolling_idx, uint8_t *out, size_t out_cap);

/** Reassembly state of one segmented transfer (client side). */
struct ras_reasm {
	uint8_t *buf;
	size_t cap;
	uint16_t seg_payload;
	bool have_first;
	bool have_last;
	uint8_t first_idx;
	/* Newest segment: number and index */
	uint16_t top_seg;
	uint8_t top_idx;
	uint16_t last_seg;
	/* Only resends follow */
	bool closed;
	size_t last_len;
	/* Received segments, by number */
	uint32_t seen[DIV_ROUND_UP(RAS_REASM_MAX_SEGS, 32)];
};

void ras_reasm_init(struct ras_reasm *r, uint8_t *buf, size_t cap);
/** Only resends follow (after Complete). */
void ras_reasm_close(struct ras_reasm *r);
/** Drop the transfer in progress; the buffer set by ras_reasm_init() is kept. */
void ras_reasm_reset(struct ras_reasm *r);
/**
 * @retval 0 Segment stored.
 * @retval -EINVAL Malformed segment.
 * @retval -ENOMEM Segment does not fit the buffer.
 * @retval -EALREADY Duplicate segment.
 * @retval -EAGAIN Segment dropped because the first segment was not received.
 */
int ras_reasm_add(struct ras_reasm *r, const uint8_t *seg, size_t seg_len);
unsigned int ras_reasm_expected(const struct ras_reasm *r);
bool ras_reasm_complete(const struct ras_reasm *r);
bool ras_reasm_first_missing_run(const struct ras_reasm *r, uint8_t *first, uint8_t *last);
size_t ras_reasm_body_len(const struct ras_reasm *r);

/** Decoded Control Point command. */
struct ras_cp_cmd {
	uint8_t op;
	uint16_t ranging_counter;
};

/**
 * @brief Parse a Control Point write.
 *
 * Get Ranging Data, ACK Ranging Data and Abort Operation are supported; every other opcode
 * returns RAS_RSP_OP_CODE_NOT_SUPPORTED.
 *
 * @return RAS_RSP_SUCCESS, or the Response Code to send back.
 */
enum ras_rsp_code ras_cp_parse(const uint8_t *data, size_t len, struct ras_cp_cmd *cmd);
size_t ras_cp_encode_complete(uint16_t counter, uint8_t *out);
size_t ras_cp_encode_response(enum ras_rsp_code code, uint8_t *out);
size_t ras_cp_encode_get(uint16_t counter, uint8_t *out);
size_t ras_cp_encode_ack(uint16_t counter, uint8_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_SERVICES_RAS_RAS_INTERNAL_H_ */
