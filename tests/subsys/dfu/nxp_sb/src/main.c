/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Unit tests for NXP SB container staging (subsys/dfu/nxp_sb).
 *
 * Runs against a simulated flash partition (chosen node zephyr,nxp-sb-staging)
 * and the RAM boot loader backend of test_boot.c, so the staging state machine,
 * the sequential write rules and the SB3.1 header validation are exercised
 * without a target. The geometry below matches tests/subsys/dfu/nxp_sb/app.overlay.
 */

#include <zephyr/ztest.h>
#include <zephyr/devicetree/partitions.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/dfu/nxp_sb.h>

#include <string.h>

#include "test_boot.h"

#define STAGING_NODE DT_CHOSEN(zephyr_nxp_sb_staging)
#define STAGING_ID   DT_PARTITION_ID(STAGING_NODE)
#define STAGING_SIZE DT_REG_SIZE(DT_MEM_FROM_PARTITION(STAGING_NODE))
#define STAGING_BASE DT_REG_ADDR(DT_MEM_FROM_PARTITION(STAGING_NODE))

#define OVERLAY_WRITE_BLOCK 16
#define OVERLAY_ERASE_BLOCK 1024

/* SB3.1 header geometry (see subsys/dfu/nxp_sb/nxp_sb_fmt_sb31.c). */
#define HDR_FIXED_LEN     60
#define BLOCK_SIZE_SHA256 292
#define HASH_LEN_SHA256   32
#define BLOCK0_LEN        (HDR_FIXED_LEN + HASH_LEN_SHA256 + 64 + 64)
#define BLOCK_COUNT       4
#define CONTAINER_LEN     (BLOCK0_LEN + BLOCK_COUNT * BLOCK_SIZE_SHA256)

#define IMAGE_TYPE_NORMAL 6

/* Number of leading bytes the core buffers and the format code inspects
 * (NXP_SB_FMT_HDR_SIZE in subsys/dfu/nxp_sb/nxp_sb_fmt.h).
 */
#define HDR_SIZE 64

static uint8_t container[CONTAINER_LEN];

static void sb_header(uint8_t *hdr, uint16_t minor, uint16_t major, uint32_t block_size,
		      uint32_t block_count, uint32_t block0_len, uint32_t image_type)
{
	memset(hdr, 0, HDR_FIXED_LEN);

	hdr[0] = 's';
	hdr[1] = 'b';
	hdr[2] = 'v';
	hdr[3] = '3';

	sys_put_le16(minor, hdr + 0x04);
	sys_put_le16(major, hdr + 0x06);
	sys_put_le32(0, hdr + 0x08);
	sys_put_le32(block_count, hdr + 0x0C);
	sys_put_le32(block_size, hdr + 0x10);
	sys_put_le64(0x1122334455667788ULL, hdr + 0x14);
	sys_put_le32(1, hdr + 0x1C);
	sys_put_le32(block0_len, hdr + 0x20);
	sys_put_le32(image_type, hdr + 0x24);
	sys_put_le32(HDR_FIXED_LEN + HASH_LEN_SHA256, hdr + 0x28);
	memcpy(hdr + 0x2C, "ztest", 5);
}

/** Build a container with a valid SB3.1 header and a recognisable payload. */
static void sb_make_valid(size_t len)
{
	for (size_t i = 0; i < len; i++) {
		container[i] = (uint8_t)(i * 7 + 3);
	}

	sb_header(container, 1, 3, BLOCK_SIZE_SHA256, BLOCK_COUNT, BLOCK0_LEN, IMAGE_TYPE_NORMAL);
}

static int upload(const uint8_t *data, size_t len, size_t chunk)
{
	for (size_t off = 0; off < len; off += chunk) {
		size_t n = MIN(chunk, len - off);
		int rc = nxp_sb_write((uint32_t)off, data + off, n,
				      (off == 0U) ? (uint32_t)len : 0U);

		if (rc != 0) {
			return rc;
		}
	}

	return 0;
}

static int read_staging_at(size_t offset, uint8_t *dst, size_t len)
{
	const struct flash_area *fa;
	int rc = flash_area_open(STAGING_ID, &fa);

	if (rc != 0) {
		return rc;
	}

	rc = flash_area_read(fa, offset, dst, len);
	flash_area_close(fa);

	return rc;
}

static int read_staging(uint8_t *dst, size_t len)
{
	return read_staging_at(0U, dst, len);
}

static enum nxp_sb_state current_state(void)
{
	struct nxp_sb_status st;

	zassert_equal(nxp_sb_get_status(&st), 0, "status request failed");

	return st.state;
}

static void suite_before(void *unused)
{
	ARG_UNUSED(unused);
	test_boot_reset();
	zassert_equal(nxp_sb_erase(0), 0, "pre-test erase failed");
	sb_make_valid(CONTAINER_LEN);
}

ZTEST(nxp_sb, test_geometry_and_initial_state)
{
	struct nxp_sb_status st;

	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_equal(st.capacity, STAGING_SIZE);
	zassert_equal(st.write_block, OVERLAY_WRITE_BLOCK);
	zassert_equal(st.erase_block, OVERLAY_ERASE_BLOCK);
	zassert_equal(st.accepted, 0);
	zassert_equal(st.expected, 0);
	zassert_equal(st.state, NXP_SB_STATE_IDLE);
	zassert_false(st.header_ok);
	zassert_equal(strcmp(st.fmt, "SB3.1"), 0);
	zassert_equal(strcmp(st.boot, "test boot"), 0);

	zassert_equal(nxp_sb_get_status(NULL), -EINVAL);
}

ZTEST(nxp_sb, test_upload_then_readback_is_byte_identical)
{
	static uint8_t readback[CONTAINER_LEN + 16];

	/* Chunk sizes deliberately not multiples of the 16 byte write block. */
	zassert_equal(upload(container, CONTAINER_LEN, 100), 0);
	zassert_equal(current_state(), NXP_SB_STATE_UPLOADING);

	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(current_state(), NXP_SB_STATE_COMMITTED);

	zassert_equal(read_staging(readback, sizeof(readback)), 0);
	zassert_mem_equal(readback, container, CONTAINER_LEN);

	/* The tail phrase is padded with the erase value, not with payload. */
	for (size_t i = CONTAINER_LEN; i < CONTAINER_LEN + (16 - (CONTAINER_LEN % 16)); i++) {
		zassert_equal(readback[i], 0xFF, "padding at %zu is 0x%02x", i, readback[i]);
	}
}

ZTEST(nxp_sb, test_offset_must_be_sequential)
{
	zassert_equal(nxp_sb_write(0, container, 64, CONTAINER_LEN), 0);

	/* Skipping bytes is refused and the session stays where it was. */
	zassert_equal(nxp_sb_write(128, container + 128, 64, 0), -EINVAL);
	zassert_equal(current_state(), NXP_SB_STATE_UPLOADING);

	struct nxp_sb_status st;

	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_equal(st.accepted, 64);

	/* Resuming from the reported offset works. */
	zassert_equal(nxp_sb_write(64, container + 64, 64, 0), 0);
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_equal(st.accepted, 128);
}

ZTEST(nxp_sb, test_announced_size_must_fit_and_be_stable)
{
	/* Larger than the staging area. */
	zassert_equal(nxp_sb_write(0, container, 64, STAGING_SIZE + 1), -EINVAL);

	/* Contradicting the size announced with the first chunk. */
	zassert_equal(nxp_sb_write(0, container, 64, CONTAINER_LEN), 0);
	zassert_equal(nxp_sb_write(64, container + 64, 64, CONTAINER_LEN + 16), -EINVAL);

	/* Going past the announced size. */
	zassert_equal(nxp_sb_write(64, container + 64, CONTAINER_LEN, 0), -EINVAL);
}

ZTEST(nxp_sb, test_rejects_bad_container_headers)
{
	struct bad_case {
		const char *what;
		uint16_t minor;
		uint16_t major;
		uint32_t block_size;
		uint32_t block_count;
		uint32_t block0_len;
	};
	const struct bad_case cases[] = {
		{"version", 2, 3, BLOCK_SIZE_SHA256, BLOCK_COUNT, BLOCK0_LEN},
		{"block size", 1, 3, 300, BLOCK_COUNT, BLOCK0_LEN},
		{"block count", 1, 3, BLOCK_SIZE_SHA256, 0, BLOCK0_LEN},
		{"header block too small", 1, 3, BLOCK_SIZE_SHA256, BLOCK_COUNT, HDR_FIXED_LEN},
		{"header block beyond file", 1, 3, BLOCK_SIZE_SHA256, BLOCK_COUNT,
		 CONTAINER_LEN + 8},
	};

	/* A corrupted magic is refused as soon as the header has been received:
	 * the rest of the container is never staged.
	 */
	sb_make_valid(CONTAINER_LEN);
	container[3] = '4';
	zassert_equal(upload(container, CONTAINER_LEN, 256), -EBADMSG);
	zassert_equal(current_state(), NXP_SB_STATE_ERROR);
	zassert_equal(nxp_sb_commit(), -EPERM, "commit accepted an invalid container");
	zassert_false(test_boot_committed(NULL));

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		zassert_equal(nxp_sb_erase(0), 0);
		sb_make_valid(CONTAINER_LEN);
		sb_header(container, cases[i].minor, cases[i].major, cases[i].block_size,
			  cases[i].block_count, cases[i].block0_len, IMAGE_TYPE_NORMAL);

		zassert_equal(upload(container, CONTAINER_LEN, 256), -EBADMSG, "%s accepted",
			      cases[i].what);
		zassert_equal(current_state(), NXP_SB_STATE_ERROR, "%s state", cases[i].what);
	}
}

ZTEST(nxp_sb, test_bad_header_is_refused_before_any_flash_write)
{
	struct nxp_sb_status st;
	static uint8_t readback[HDR_SIZE + 16];

	sb_make_valid(CONTAINER_LEN);
	container[0] = 'X';

	zassert_equal(nxp_sb_write(0, container, HDR_SIZE, CONTAINER_LEN), -EBADMSG);
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_false(st.header_ok, "rejected header reported as validated");
	zassert_equal(st.state, NXP_SB_STATE_ERROR);

	/* Judging the header took HDR_SIZE bytes; the staging area is untouched,
	 * so a client that sent the wrong file paid for a few dozen bytes instead
	 * of the whole transfer.
	 */
	zassert_equal(read_staging(readback, sizeof(readback)), 0);

	for (size_t i = 0; i < sizeof(readback); i++) {
		zassert_equal(readback[i], 0xFF, "byte %zu was staged despite a bad header", i);
	}
}

ZTEST(nxp_sb, test_header_ok_flag_tracks_validation)
{
	struct nxp_sb_status st;
	static uint8_t readback[16];

	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_false(st.header_ok, "fresh session claims a validated header");

	/* One byte short of a complete header: accepted, but nothing staged. */
	zassert_equal(nxp_sb_write(0, container, HDR_SIZE - 1, CONTAINER_LEN), 0);
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_false(st.header_ok, "incomplete header reported as validated");
	zassert_equal(st.accepted, HDR_SIZE - 1);

	zassert_equal(read_staging(readback, sizeof(readback)), 0);

	for (size_t i = 0; i < sizeof(readback); i++) {
		zassert_equal(readback[i], 0xFF, "byte %zu staged before a valid header", i);
	}

	/* Completing the header is what puts the first bytes in flash. */
	zassert_equal(nxp_sb_write(HDR_SIZE - 1, container + HDR_SIZE - 1, 1, 0), 0);
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_true(st.header_ok);

	zassert_equal(read_staging(readback, sizeof(readback)), 0);
	zassert_equal(memcmp(readback, container, sizeof(readback)), 0, "header not staged");
}

ZTEST(nxp_sb, test_header_may_arrive_in_tiny_pieces)
{
	static uint8_t readback[CONTAINER_LEN];
	struct nxp_sb_status st;

	/* Chunks that split the header over many calls must still be staged in
	 * one whole header-sized piece.
	 */
	zassert_equal(upload(container, CONTAINER_LEN, 7), 0);
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_true(st.header_ok);
	zassert_equal(st.accepted, CONTAINER_LEN);

	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(read_staging(readback, sizeof(readback)), 0);
	zassert_mem_equal(readback, container, CONTAINER_LEN);
}

ZTEST(nxp_sb, test_container_shorter_than_header_is_refused)
{
	/* The announced container is smaller than the header to inspect. */
	zassert_equal(nxp_sb_write(0, container, 32, 32), 0);
	zassert_equal(nxp_sb_commit(), -EBADMSG);
	zassert_equal(current_state(), NXP_SB_STATE_ERROR);
	zassert_false(test_boot_committed(NULL));
}

ZTEST(nxp_sb, test_commit_states)
{
	/* Nothing to commit in the idle state. */
	zassert_equal(nxp_sb_commit(), -EPERM);

	zassert_equal(upload(container, CONTAINER_LEN, 333), 0);
	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(current_state(), NXP_SB_STATE_COMMITTED);
	zassert_equal(nxp_sb_commit(), -EALREADY);
	zassert_equal(current_state(), NXP_SB_STATE_COMMITTED);
}

ZTEST(nxp_sb, test_commit_hands_the_staged_container_to_the_boot_loader)
{
	struct nxp_sb_boot_req req;
	struct nxp_sb_status st;

	zassert_equal(upload(container, CONTAINER_LEN, 333), 0);
	zassert_false(test_boot_committed(NULL), "request stored before the commit");

	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_equal(st.accepted, CONTAINER_LEN);
	zassert_equal(st.expected, CONTAINER_LEN);

	/* The boot loader is told where the container is and how long it is. */
	zassert_true(test_boot_committed(&req));
	zassert_equal(req.addr, STAGING_BASE);
	zassert_equal(req.size, CONTAINER_LEN);
}

ZTEST(nxp_sb, test_backend_commit_failure_keeps_the_upload_open)
{
	test_boot_fail(-EIO, 0, 0);
	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), -EIO);
	zassert_equal(current_state(), NXP_SB_STATE_UPLOADING);
	zassert_false(test_boot_committed(NULL));

	/* The same container can be committed once the backend works again. */
	test_boot_fail(0, 0, 0);
	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(current_state(), NXP_SB_STATE_COMMITTED);
	zassert_true(test_boot_committed(NULL));
}

ZTEST(nxp_sb, test_result_and_names)
{
	enum nxp_sb_result res = NXP_SB_RESULT_FAILURE;

	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), 0);

	zassert_equal(nxp_sb_get_result(&res), 0);
	zassert_equal(res, NXP_SB_RESULT_NONE, "result reported before the boot loader ran");

	/* The result is reported as the backend gives it, however often it is read. */
	test_boot_set_result(NXP_SB_RESULT_UNKNOWN);
	zassert_equal(nxp_sb_get_result(&res), 0);
	zassert_equal(res, NXP_SB_RESULT_UNKNOWN);

	test_boot_set_result(NXP_SB_RESULT_SUCCESS);

	for (int i = 0; i < 3; i++) {
		zassert_equal(nxp_sb_get_result(&res), 0);
		zassert_equal(res, NXP_SB_RESULT_SUCCESS, "outcome lost after read %d", i);
	}

	/* A backend that cannot read its result is reported as unknown. */
	test_boot_fail(0, -EIO, 0);
	zassert_equal(nxp_sb_get_result(&res), -EIO);
	zassert_equal(res, NXP_SB_RESULT_UNKNOWN);

	zassert_equal(nxp_sb_get_result(NULL), -EINVAL);

	zassert_equal(strcmp(nxp_sb_result_name(NXP_SB_RESULT_NONE), "none"), 0);
	zassert_equal(strcmp(nxp_sb_result_name(NXP_SB_RESULT_SUCCESS), "success"), 0);
	zassert_equal(strcmp(nxp_sb_result_name(NXP_SB_RESULT_FAILURE), "failure"), 0);
	zassert_equal(strcmp(nxp_sb_result_name(NXP_SB_RESULT_UNKNOWN), "unknown"), 0);
	zassert_not_null(nxp_sb_result_name((enum nxp_sb_result)42));
}

ZTEST(nxp_sb, test_cancel_withdraws_the_request_and_the_result)
{
	enum nxp_sb_result res = NXP_SB_RESULT_NONE;

	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), 0);
	test_boot_set_result(NXP_SB_RESULT_FAILURE);

	zassert_equal(nxp_sb_cancel(), 0);
	zassert_false(test_boot_committed(NULL), "cancel left the request behind");
	zassert_equal(nxp_sb_get_result(&res), 0);
	zassert_equal(res, NXP_SB_RESULT_NONE);

	/* The container is still staged, so it can be committed again. */
	zassert_equal(current_state(), NXP_SB_STATE_UPLOADING);
	zassert_equal(nxp_sb_commit(), 0);
	zassert_true(test_boot_committed(NULL));
}

ZTEST(nxp_sb, test_cancel_outside_of_commit_keeps_the_session)
{
	zassert_equal(nxp_sb_cancel(), 0);
	zassert_equal(current_state(), NXP_SB_STATE_IDLE);

	zassert_equal(nxp_sb_write(0, container, 64, CONTAINER_LEN), 0);
	zassert_equal(nxp_sb_cancel(), 0);
	zassert_equal(current_state(), NXP_SB_STATE_UPLOADING);
}

ZTEST(nxp_sb, test_erase_withdraws_the_request)
{
	struct nxp_sb_status st;

	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), 0);
	zassert_true(test_boot_committed(NULL));

	/* The request points at the area that is about to be erased. */
	zassert_equal(nxp_sb_erase(0), 0);
	zassert_false(test_boot_committed(NULL), "erase left a request pointing at erased flash");

	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_equal(st.state, NXP_SB_STATE_IDLE);
	zassert_equal(st.accepted, 0);
	zassert_false(st.header_ok);
}

ZTEST(nxp_sb, test_erase_fails_when_the_request_cannot_be_withdrawn)
{
	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), 0);

	test_boot_fail(0, 0, -EIO);
	zassert_equal(nxp_sb_erase(0), -EIO);

	/* Nothing was erased, the session is untouched. */
	zassert_equal(current_state(), NXP_SB_STATE_COMMITTED);
}

ZTEST(nxp_sb, test_erase_of_partial_area)
{
	static uint8_t readback[OVERLAY_ERASE_BLOCK];

	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), 0);

	zassert_equal(nxp_sb_erase(OVERLAY_ERASE_BLOCK), 0);
	zassert_equal(read_staging(readback, sizeof(readback)), 0);

	for (size_t i = 0; i < sizeof(readback); i++) {
		zassert_equal(readback[i], 0xFF, "byte %zu not erased", i);
	}

	/* Beyond the erased part the payload is untouched. */
	zassert_equal(read_staging_at(OVERLAY_ERASE_BLOCK, readback, 16), 0);
	zassert_equal(memcmp(readback, container + OVERLAY_ERASE_BLOCK, 16), 0);
}

ZTEST(nxp_sb, test_new_session_erases_what_the_previous_one_staged)
{
	static uint8_t readback[CONTAINER_LEN];

	/* Stage a whole container, then start over at offset 0 without an explicit
	 * erase: the pages the first container used have to be erased again before
	 * the second one is programmed, or the flash refuses the write (an ECC
	 * phrase can only be programmed once per erase).
	 */
	zassert_equal(upload(container, CONTAINER_LEN, 256), 0);
	zassert_equal(nxp_sb_commit(), 0);
	zassert_true(test_boot_committed(NULL));

	/* A different payload, so a stale read-back cannot pass for the new one. */
	for (size_t i = HDR_SIZE; i < CONTAINER_LEN; i++) {
		container[i] = (uint8_t)(i * 11 + 5);
	}

	zassert_equal(upload(container, CONTAINER_LEN, 256), 0,
		      "second session at offset 0 refused");
	zassert_false(test_boot_committed(NULL), "the old request survived a new upload");
	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(read_staging(readback, sizeof(readback)), 0);
	zassert_mem_equal(readback, container, CONTAINER_LEN);
}

ZTEST(nxp_sb, test_commit_refuses_a_truncated_upload)
{
	struct nxp_sb_status st;

	/* Half of the announced container: what has been received is not what was
	 * announced.
	 */
	zassert_equal(nxp_sb_write(0, container, CONTAINER_LEN / 2, CONTAINER_LEN), 0);

	zassert_equal(nxp_sb_commit(), -EINVAL, "truncated container committed");
	zassert_equal(current_state(), NXP_SB_STATE_UPLOADING);
	zassert_false(test_boot_committed(NULL), "truncated container offered to the boot loader");

	/* The upload can still be completed from where it stopped. */
	zassert_equal(nxp_sb_get_status(&st), 0);
	zassert_equal(st.accepted, CONTAINER_LEN / 2);
	int rc = nxp_sb_write(st.accepted, container + st.accepted, CONTAINER_LEN - st.accepted, 0);

	zassert_equal(rc, 0);
	zassert_equal(nxp_sb_commit(), 0);
	zassert_equal(current_state(), NXP_SB_STATE_COMMITTED);
}

ZTEST(nxp_sb, test_state_names)
{
	zassert_equal(strcmp(nxp_sb_state_name(NXP_SB_STATE_IDLE), "idle"), 0);
	zassert_equal(strcmp(nxp_sb_state_name(NXP_SB_STATE_UPLOADING), "uploading"), 0);
	zassert_equal(strcmp(nxp_sb_state_name(NXP_SB_STATE_COMMITTED), "committed"), 0);
	zassert_equal(strcmp(nxp_sb_state_name(NXP_SB_STATE_ERROR), "error"), 0);
	zassert_not_null(nxp_sb_state_name((enum nxp_sb_state)99));
}

ZTEST_SUITE(nxp_sb, NULL, NULL, suite_before, NULL, NULL);
