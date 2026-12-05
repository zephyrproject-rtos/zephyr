/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Tests of the MCUmgr NXP SB staging group.
 *
 * Requests go through the SMP dummy transport, so the whole path is exercised:
 * SMP header, CBOR decoding, the group handlers, the nxp_sb staging core on a
 * simulated flash and the RAM boot loader backend of test_boot.c.
 */

#include <zephyr/ztest.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/transport/smp_dummy.h>
#include <zephyr/mgmt/mcumgr/grp/nxp_sb_mgmt/nxp_sb_mgmt.h>
#include <zephyr/dfu/nxp_sb.h>

#include <zcbor_common.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include <string.h>

#include "test_boot.h"

#define SMP_RESPONSE_WAIT_TIME 3

#define SMP_HDR_LEN   8
#define SMP_VERSION_2 0x08
#define SMP_OP_READ   0
#define SMP_OP_WRITE  2

#define STAGING_SIZE        (64 * 1024)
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

/* Data bytes per upload request. The dummy transport holds one request line. */
#define CHUNK_LEN 256

static uint8_t container[CONTAINER_LEN];
static uint8_t frame[SMP_HDR_LEN + 640];
static uint8_t seq;

/** Fields of interest in a response; a "has_" flag tells whether the key was present. */
struct rsp {
	bool has_off;
	bool has_res;
	bool has_err;
	uint32_t off;
	uint32_t res;
	uint32_t cap;
	uint32_t exp;
	uint32_t blk;
	uint32_t erase;
	uint32_t err_group;
	uint32_t err_rc;
	char state[16];
	char fmt[16];
	char boot[32];
};

static void sb_make_valid(void)
{
	for (size_t i = 0; i < sizeof(container); i++) {
		container[i] = (uint8_t)(i * 7 + 3);
	}

	memset(container, 0, HDR_FIXED_LEN);
	memcpy(container, "sbv3", 4);
	sys_put_le16(1, container + 0x04);
	sys_put_le16(3, container + 0x06);
	sys_put_le32(BLOCK_COUNT, container + 0x0C);
	sys_put_le32(BLOCK_SIZE_SHA256, container + 0x10);
	sys_put_le32(1, container + 0x1C);
	sys_put_le32(BLOCK0_LEN, container + 0x20);
	sys_put_le32(IMAGE_TYPE_NORMAL, container + 0x24);
	sys_put_le32(HDR_FIXED_LEN + HASH_LEN_SHA256, container + 0x28);
}

static bool copy_tstr(zcbor_state_t *zsd, char *dst, size_t dst_size)
{
	struct zcbor_string str;

	if (!zcbor_tstr_decode(zsd, &str) || str.len >= dst_size) {
		return false;
	}

	memcpy(dst, str.value, str.len);
	dst[str.len] = '\0';

	return true;
}

static void parse_err(zcbor_state_t *zsd, struct rsp *r)
{
	struct zcbor_string key;

	zassert_true(zcbor_map_start_decode(zsd), "bad err map");

	while (!zcbor_array_at_end(zsd)) {
		zassert_true(zcbor_tstr_decode(zsd, &key), "bad err key");

		if (key.len == 5 && memcmp(key.value, "group", 5) == 0) {
			zassert_true(zcbor_uint32_decode(zsd, &r->err_group));
		} else if (key.len == 2 && memcmp(key.value, "rc", 2) == 0) {
			zassert_true(zcbor_uint32_decode(zsd, &r->err_rc));
		} else {
			zassert_true(zcbor_any_skip(zsd, NULL));
		}
	}

	zassert_true(zcbor_map_end_decode(zsd), "bad err map end");
	r->has_err = true;
}

static bool key_is(const struct zcbor_string *key, const char *name)
{
	return key->len == strlen(name) && memcmp(key->value, name, key->len) == 0;
}

static void parse_response(const uint8_t *payload, size_t len, struct rsp *r)
{
	ZCBOR_STATE_D(zsd, 2, payload, len, 1, 0);
	struct zcbor_string key;

	memset(r, 0, sizeof(*r));

	zassert_true(zcbor_map_start_decode(zsd), "response is not a map");

	while (!zcbor_array_at_end(zsd)) {
		zassert_true(zcbor_tstr_decode(zsd, &key), "bad response key");

		if (key_is(&key, "off")) {
			zassert_true(zcbor_uint32_decode(zsd, &r->off));
			r->has_off = true;
		} else if (key_is(&key, "res")) {
			zassert_true(zcbor_uint32_decode(zsd, &r->res));
			r->has_res = true;
		} else if (key_is(&key, "cap")) {
			zassert_true(zcbor_uint32_decode(zsd, &r->cap));
		} else if (key_is(&key, "exp")) {
			zassert_true(zcbor_uint32_decode(zsd, &r->exp));
		} else if (key_is(&key, "blk")) {
			zassert_true(zcbor_uint32_decode(zsd, &r->blk));
		} else if (key_is(&key, "erase")) {
			zassert_true(zcbor_uint32_decode(zsd, &r->erase));
		} else if (key_is(&key, "state")) {
			zassert_true(copy_tstr(zsd, r->state, sizeof(r->state)));
		} else if (key_is(&key, "fmt")) {
			zassert_true(copy_tstr(zsd, r->fmt, sizeof(r->fmt)));
		} else if (key_is(&key, "boot")) {
			zassert_true(copy_tstr(zsd, r->boot, sizeof(r->boot)));
		} else if (key_is(&key, "err")) {
			parse_err(zsd, r);
		} else {
			zassert_true(zcbor_any_skip(zsd, NULL), "cannot skip key");
		}
	}

	zassert_true(zcbor_map_end_decode(zsd), "bad response map end");
}

/** Send one SMP request (header + @p cbor) and decode the response. */
static void transact(uint8_t op, uint8_t id, size_t cbor_len, struct rsp *r)
{
	struct net_buf *nb;

	frame[0] = SMP_VERSION_2 | op;
	frame[1] = 0;
	sys_put_be16(cbor_len, &frame[2]);
	sys_put_be16(NXP_SB_MGMT_GROUP_ID, &frame[4]);
	frame[6] = seq++;
	frame[7] = id;

	smp_dummy_enable();
	smp_dummy_clear_state();

	zassert_equal(smp_dummy_tx_pkt(frame, SMP_HDR_LEN + cbor_len), 0);
	smp_dummy_add_data();

	zassert_true(smp_dummy_wait_for_data(SMP_RESPONSE_WAIT_TIME), "no response");

	nb = smp_dummy_get_outgoing();
	smp_dummy_disable();
	zassert_not_null(nb, "response frame is invalid");
	zassert_true(nb->len > SMP_HDR_LEN, "response too short: %u", nb->len);
	zassert_equal(nb->data[0], SMP_VERSION_2 | (op + 1), "unexpected response op");
	zassert_equal(sys_get_be16(&nb->data[4]), NXP_SB_MGMT_GROUP_ID);
	zassert_equal(nb->data[7], id);

	parse_response(nb->data + SMP_HDR_LEN, nb->len - SMP_HDR_LEN, r);
	net_buf_unref(nb);
}

static size_t encode_empty_map(void)
{
	ZCBOR_STATE_E(zse, 2, frame + SMP_HDR_LEN, sizeof(frame) - SMP_HDR_LEN, 1);

	zassert_true(zcbor_map_start_encode(zse, 1) && zcbor_map_end_encode(zse, 1));

	return zse->payload - (frame + SMP_HDR_LEN);
}

static size_t encode_upload(uint32_t off, const uint8_t *data, size_t len, uint32_t total)
{
	ZCBOR_STATE_E(zse, 2, frame + SMP_HDR_LEN, sizeof(frame) - SMP_HDR_LEN, 1);
	bool ok;

	ok = zcbor_map_start_encode(zse, 3) && zcbor_tstr_put_lit(zse, "off") &&
	     zcbor_uint32_put(zse, off) && zcbor_tstr_put_lit(zse, "data") &&
	     zcbor_bstr_encode_ptr(zse, data, len);

	if (ok && total != 0U) {
		ok = zcbor_tstr_put_lit(zse, "len") && zcbor_uint32_put(zse, total);
	}

	ok = ok && zcbor_map_end_encode(zse, 3);
	zassert_true(ok, "upload request does not fit");

	return zse->payload - (frame + SMP_HDR_LEN);
}

static size_t encode_result_clear(void)
{
	ZCBOR_STATE_E(zse, 2, frame + SMP_HDR_LEN, sizeof(frame) - SMP_HDR_LEN, 1);

	zassert_true(zcbor_map_start_encode(zse, 1) && zcbor_tstr_put_lit(zse, "clear") &&
		     zcbor_bool_put(zse, true) && zcbor_map_end_encode(zse, 1));

	return zse->payload - (frame + SMP_HDR_LEN);
}

static void do_status(struct rsp *r)
{
	transact(SMP_OP_READ, NXP_SB_MGMT_ID_STATUS, encode_empty_map(), r);
	zassert_false(r->has_err, "status failed: rc %u", r->err_rc);
}

static void do_upload(uint32_t off, const uint8_t *data, size_t len, uint32_t total, struct rsp *r)
{
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_UPLOAD, encode_upload(off, data, len, total), r);
}

/** Upload the whole container in CHUNK_LEN pieces. */
static void upload_container(size_t len)
{
	struct rsp r;

	for (size_t off = 0; off < len; off += CHUNK_LEN) {
		size_t n = MIN(CHUNK_LEN, len - off);

		do_upload(off, container + off, n, (off == 0U) ? len : 0U, &r);
		zassert_false(r.has_err, "upload failed at %zu: rc %u", off, r.err_rc);
		zassert_true(r.has_off);
		zassert_equal(r.off, off + n, "offset after chunk at %zu", off);
	}
}

static void expect_error(const struct rsp *r, enum nxp_sb_mgmt_err err)
{
	zassert_true(r->has_err, "error expected");
	zassert_equal(r->err_group, NXP_SB_MGMT_GROUP_ID);
	zassert_equal(r->err_rc, err, "error %u, expected %d", r->err_rc, err);
}

static void suite_before(void *unused)
{
	ARG_UNUSED(unused);
	test_boot_reset();
	zassert_equal(nxp_sb_erase(0), 0, "pre-test erase failed");
	sb_make_valid();
}

ZTEST(nxp_sb_mgmt, test_status_of_a_fresh_session)
{
	struct rsp r;

	do_status(&r);

	zassert_equal(r.cap, STAGING_SIZE);
	zassert_equal(r.off, 0);
	zassert_equal(r.exp, 0);
	zassert_equal(r.blk, OVERLAY_WRITE_BLOCK);
	zassert_equal(r.erase, OVERLAY_ERASE_BLOCK);
	zassert_equal(strcmp(r.state, "idle"), 0, "state '%s'", r.state);
	zassert_equal(strcmp(r.fmt, "SB3.1"), 0, "fmt '%s'", r.fmt);
	zassert_equal(strcmp(r.boot, "test boot"), 0, "boot '%s'", r.boot);
	zassert_true(r.has_res);
	zassert_equal(r.res, NXP_SB_RESULT_NONE);
}

ZTEST(nxp_sb_mgmt, test_upload_commit_and_result)
{
	struct rsp r;

	upload_container(CONTAINER_LEN);

	do_status(&r);
	zassert_equal(strcmp(r.state, "uploading"), 0, "state '%s'", r.state);
	zassert_equal(r.off, CONTAINER_LEN);
	zassert_equal(r.exp, CONTAINER_LEN);
	zassert_false(test_boot_committed(NULL), "request stored before the commit");

	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	zassert_false(r.has_err, "commit failed: rc %u", r.err_rc);
	zassert_equal(r.off, CONTAINER_LEN);
	zassert_true(r.has_res);
	zassert_equal(r.res, NXP_SB_RESULT_NONE, "result reported before the boot loader ran");

	struct nxp_sb_boot_req req;

	zassert_true(test_boot_committed(&req));
	zassert_equal(req.size, CONTAINER_LEN);

	do_status(&r);
	zassert_equal(strcmp(r.state, "committed"), 0, "state '%s'", r.state);

	/* Committing again is answered the same way. */
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	zassert_false(r.has_err);
	zassert_equal(r.off, CONTAINER_LEN);

	/* The boot loader ran and left a result. */
	test_boot_set_result(NXP_SB_RESULT_SUCCESS);

	transact(SMP_OP_READ, NXP_SB_MGMT_ID_RESULT, encode_empty_map(), &r);
	zassert_false(r.has_err);
	zassert_true(r.has_res);
	zassert_equal(r.res, NXP_SB_RESULT_SUCCESS);

	do_status(&r);
	zassert_equal(r.res, NXP_SB_RESULT_SUCCESS);
}

ZTEST(nxp_sb_mgmt, test_result_clear_withdraws_the_request)
{
	struct rsp r;

	upload_container(CONTAINER_LEN);
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	zassert_false(r.has_err);
	test_boot_set_result(NXP_SB_RESULT_FAILURE);
	zassert_true(test_boot_committed(NULL));

	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_RESULT, encode_result_clear(), &r);
	zassert_false(r.has_err, "clear failed: rc %u", r.err_rc);
	zassert_true(r.has_res);
	zassert_equal(r.res, NXP_SB_RESULT_NONE);
	zassert_false(test_boot_committed(NULL), "clear left the request behind");

	/* The container is still staged, so it can be committed again. */
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	zassert_false(r.has_err);
	zassert_true(test_boot_committed(NULL));
}

ZTEST(nxp_sb_mgmt, test_commit_refuses_a_truncated_upload)
{
	struct rsp r;

	/* Half of the announced container. */
	do_upload(0, container, CHUNK_LEN, CONTAINER_LEN, &r);
	zassert_false(r.has_err);
	zassert_equal(r.off, CHUNK_LEN);

	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	expect_error(&r, NXP_SB_MGMT_ERR_WRONG_STATE);
	zassert_false(test_boot_committed(NULL), "truncated container offered to the boot loader");

	/* The upload resumes where it stopped. */
	do_status(&r);
	zassert_equal(strcmp(r.state, "uploading"), 0, "state '%s'", r.state);
	zassert_equal(r.off, CHUNK_LEN);
}

ZTEST(nxp_sb_mgmt, test_commit_without_an_upload)
{
	struct rsp r;

	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	expect_error(&r, NXP_SB_MGMT_ERR_WRONG_STATE);
}

ZTEST(nxp_sb_mgmt, test_bad_container_is_rejected)
{
	struct rsp r;

	container[0] = 'X';
	do_upload(0, container, CHUNK_LEN, CONTAINER_LEN, &r);
	expect_error(&r, NXP_SB_MGMT_ERR_CONTAINER_REJECTED);

	do_status(&r);
	zassert_equal(strcmp(r.state, "error"), 0, "state '%s'", r.state);

	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	expect_error(&r, NXP_SB_MGMT_ERR_WRONG_STATE);
	zassert_false(test_boot_committed(NULL));
}

ZTEST(nxp_sb_mgmt, test_backend_failure_on_commit)
{
	struct rsp r;

	upload_container(CONTAINER_LEN);

	test_boot_fail(-EIO, 0, 0);
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	expect_error(&r, NXP_SB_MGMT_ERR_BACKEND_FAILED);

	/* The same container can be committed once the backend works again. */
	test_boot_fail(0, 0, 0);
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	zassert_false(r.has_err);
	zassert_true(test_boot_committed(NULL));
}

ZTEST(nxp_sb_mgmt, test_result_failure_is_reported)
{
	struct rsp r;

	test_boot_fail(0, -EIO, 0);
	transact(SMP_OP_READ, NXP_SB_MGMT_ID_RESULT, encode_empty_map(), &r);
	expect_error(&r, NXP_SB_MGMT_ERR_RESULT_FAILED);
}

ZTEST(nxp_sb_mgmt, test_misplaced_chunk_gets_the_resume_offset)
{
	struct rsp r;

	do_upload(0, container, 64, CONTAINER_LEN, &r);
	zassert_false(r.has_err);
	zassert_equal(r.off, 64);

	/* Skipping bytes: the answer is the offset to continue from, not an error. */
	do_upload(128, container + 128, 64, 0, &r);
	zassert_false(r.has_err);
	zassert_true(r.has_off);
	zassert_equal(r.off, 64);

	do_upload(64, container + 64, 64, 0, &r);
	zassert_false(r.has_err);
	zassert_equal(r.off, 128);
}

ZTEST(nxp_sb_mgmt, test_erase_resets_the_session)
{
	struct rsp r;

	upload_container(CONTAINER_LEN);
	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_COMMIT, encode_empty_map(), &r);
	zassert_false(r.has_err);
	zassert_true(test_boot_committed(NULL));

	transact(SMP_OP_WRITE, NXP_SB_MGMT_ID_ERASE, encode_empty_map(), &r);
	zassert_false(r.has_err, "erase failed: rc %u", r.err_rc);
	zassert_true(r.has_off);
	zassert_equal(r.off, 0);
	zassert_false(test_boot_committed(NULL), "erase left a request pointing at erased flash");

	do_status(&r);
	zassert_equal(strcmp(r.state, "idle"), 0, "state '%s'", r.state);
	zassert_equal(r.off, 0);
}

ZTEST_SUITE(nxp_sb_mgmt, NULL, NULL, suite_before, NULL, NULL);
