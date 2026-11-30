/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief MCUmgr (SMP) handlers for staging NXP SB containers.
 *
 * Thin protocol layer: it only decodes CBOR and calls the @c nxp_sb_* API
 * (see include/zephyr/dfu/nxp_sb.h). No flash access happens here, and no MCUboot
 * slot/swap concepts are used.
 *
 * CBOR contract:
 *
 *  status   (read)   -> cap, off, exp, state, blk, erase, fmt, boot, res
 *  upload   (write)  <- off, data, len          -> off
 *  erase    (write)  <- len                     -> off
 *  commit   (write)                             -> off, res
 *  result   (read)                              -> res
 *  result   (write)  <- clear                   -> res
 *
 * This group never resets the device: committing only stores the request. The
 * application decides when to reboot, because it may have work to finish first.
 */

#include <zephyr/kernel.h>
#include <zephyr/mgmt/mcumgr/grp/nxp_sb_mgmt/nxp_sb_mgmt.h>
#include <zephyr/mgmt/mcumgr/mgmt/handlers.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/smp/smp.h>
#include <zephyr/dfu/nxp_sb.h>
#include <mgmt/mcumgr/util/zcbor_bulk.h>

#include <zcbor_common.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include <string.h>

#define LOG_LEVEL CONFIG_MCUMGR_GRP_NXP_SB_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mcumgr_grp_nxp_sb);

/** Longest state name encoded in a response. */
#define NXP_SB_MGMT_STATE_NAME_MAX 15

static bool nxp_sb_mgmt_put_offset(zcbor_state_t *zse, uint32_t off)
{
	return zcbor_tstr_put_lit(zse, "off") && zcbor_uint32_put(zse, off);
}

static bool nxp_sb_mgmt_put_result(zcbor_state_t *zse, enum nxp_sb_result res)
{
	return zcbor_tstr_put_lit(zse, "res") && zcbor_uint32_put(zse, (uint32_t)res);
}

static int nxp_sb_mgmt_error(struct smp_streamer *ctxt, enum nxp_sb_mgmt_err err)
{
	bool ok = smp_add_cmd_err(ctxt->writer->zs, NXP_SB_MGMT_GROUP_ID, err);

	return MGMT_RETURN_CHECK(ok);
}

/**
 * Command handler: status (read)
 */
static int nxp_sb_mgmt_status(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	struct nxp_sb_status st;
	enum nxp_sb_result res = NXP_SB_RESULT_NONE;
	bool ok;

	int rc = nxp_sb_get_status(&st);

	if (rc != 0) {
		LOG_ERR("Staging status unavailable: %d", rc);
		return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_STATUS_FAILED);
	}

	/* A backend that cannot tell the result is reported as "none". */
	if (nxp_sb_get_result(&res) != 0) {
		res = NXP_SB_RESULT_NONE;
	}

	ok = zcbor_tstr_put_lit(zse, "cap") && zcbor_uint32_put(zse, st.capacity) &&
	     zcbor_tstr_put_lit(zse, "off") && zcbor_uint32_put(zse, st.accepted) &&
	     zcbor_tstr_put_lit(zse, "exp") && zcbor_uint32_put(zse, st.expected) &&
	     zcbor_tstr_put_lit(zse, "state") &&
	     zcbor_tstr_put_term(zse, nxp_sb_state_name(st.state), NXP_SB_MGMT_STATE_NAME_MAX) &&
	     zcbor_tstr_put_lit(zse, "blk") && zcbor_uint32_put(zse, st.write_block) &&
	     zcbor_tstr_put_lit(zse, "erase") && zcbor_uint32_put(zse, st.erase_block) &&
	     zcbor_tstr_put_lit(zse, "fmt") && zcbor_tstr_encode_ptr(zse, st.fmt, strlen(st.fmt)) &&
	     zcbor_tstr_put_lit(zse, "boot") &&
	     zcbor_tstr_encode_ptr(zse, st.boot, strlen(st.boot)) &&
	     nxp_sb_mgmt_put_result(zse, res);

	return MGMT_RETURN_CHECK(ok);
}

/**
 * Command handler: upload (write)
 *
 * A chunk that does not continue the session is answered like MCUmgr image
 * upload: a successful response carrying the offset the client must resume from.
 */
static int nxp_sb_mgmt_upload(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	struct zcbor_string data = {0};
	size_t decoded = 0;
	size_t off = SIZE_MAX;
	size_t total = 0;
	bool ok;

	struct zcbor_map_decode_key_val upload_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("off", zcbor_size_decode, &off),
		ZCBOR_MAP_DECODE_KEY_DECODER("data", zcbor_bstr_decode, &data),
		ZCBOR_MAP_DECODE_KEY_DECODER("len", zcbor_size_decode, &total),
	};

	ok = zcbor_map_decode_bulk(zsd, upload_decode, ARRAY_SIZE(upload_decode), &decoded) == 0;
	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	if (data.len == 0U || off == SIZE_MAX) {
		return MGMT_ERR_EINVAL;
	}

	struct nxp_sb_status st;

	if (nxp_sb_get_status(&st) != 0) {
		return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_STATUS_FAILED);
	}

	if (off != st.accepted) {
		LOG_WRN("Upload offset %zu does not match staged %u", off, st.accepted);
		ok = nxp_sb_mgmt_put_offset(zse, st.accepted);
		return MGMT_RETURN_CHECK(ok);
	}

	int rc = nxp_sb_write((uint32_t)off, data.value, data.len, (uint32_t)total);

	if (rc == -EINVAL) {
		/* Size or offset rejected: report where the client has to continue. */
		(void)nxp_sb_get_status(&st);
		ok = nxp_sb_mgmt_put_offset(zse, st.accepted);
		return MGMT_RETURN_CHECK(ok);
	}

	if (rc == -EBADMSG) {
		/* The container header was refused. The session is in error and the
		 * staging area holds nothing useful: say so instead of letting the
		 * client push the rest of the file.
		 */
		LOG_WRN("Container rejected at offset %zu: %d", off, rc);
		return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_CONTAINER_REJECTED);
	}

	if (rc != 0) {
		LOG_ERR("Staging write of %zu bytes at %zu failed: %d", data.len, off, rc);
		return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_STAGING_FAILED);
	}

	ok = nxp_sb_mgmt_put_offset(zse, (uint32_t)(off + data.len));

	return MGMT_RETURN_CHECK(ok);
}

/**
 * Command handler: erase (write)
 *
 * Optional "len" erases only that many bytes from the start of the staging area;
 * without it the whole area is erased. The session always returns to idle.
 */
static int nxp_sb_mgmt_erase(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	size_t decoded = 0;
	size_t len = 0;
	bool ok;

	struct zcbor_map_decode_key_val erase_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("len", zcbor_size_decode, &len),
	};

	ok = zcbor_map_decode_bulk(zsd, erase_decode, ARRAY_SIZE(erase_decode), &decoded) == 0;
	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	int rc = nxp_sb_erase(len);

	if (rc != 0) {
		LOG_ERR("Staging erase failed: %d", rc);
		return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_STAGING_FAILED);
	}

	ok = nxp_sb_mgmt_put_offset(zse, 0);

	return MGMT_RETURN_CHECK(ok);
}

/**
 * Command handler: commit (write)
 *
 * Hands the container to the boot loader. The device is not reset here: the
 * response is sent and the application resets whenever it is ready, with
 * sys_reboot() or by itself.
 */
static int nxp_sb_mgmt_commit(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	struct nxp_sb_status st;
	enum nxp_sb_result res = NXP_SB_RESULT_NONE;
	int rc = nxp_sb_commit();

	/* Committing a committed container is not an error: answer again. */
	if (rc != 0 && rc != -EALREADY) {
		LOG_ERR("Cannot commit the container: %d", rc);

		switch (rc) {
		case -EBADMSG:
			return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_CONTAINER_REJECTED);
		case -EPERM:
		case -EINVAL:
			return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_WRONG_STATE);
		default:
			return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_BACKEND_FAILED);
		}
	}

	(void)nxp_sb_get_status(&st);
	(void)nxp_sb_get_result(&res);

	if (!nxp_sb_mgmt_put_offset(zse, st.accepted) || !nxp_sb_mgmt_put_result(zse, res)) {
		return MGMT_ERR_EMSGSIZE;
	}

	return MGMT_ERR_EOK;
}

static int nxp_sb_mgmt_result_read(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	enum nxp_sb_result res = NXP_SB_RESULT_NONE;
	bool ok;

	int rc = nxp_sb_get_result(&res);

	if (rc != 0) {
		LOG_ERR("Reading the boot loader result failed: %d", rc);
		return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_RESULT_FAILED);
	}

	ok = nxp_sb_mgmt_put_result(zse, res);

	return MGMT_RETURN_CHECK(ok);
}

static int nxp_sb_mgmt_result_write(struct smp_streamer *ctxt)
{
	zcbor_state_t *zsd = ctxt->reader->zs;
	size_t decoded = 0;
	bool clear = false;
	bool ok;

	struct zcbor_map_decode_key_val result_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("clear", zcbor_bool_decode, &clear),
	};

	ok = zcbor_map_decode_bulk(zsd, result_decode, ARRAY_SIZE(result_decode), &decoded) == 0;
	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	if (clear) {
		int rc = nxp_sb_cancel();

		if (rc != 0) {
			LOG_ERR("Withdrawing the update request failed: %d", rc);
			return nxp_sb_mgmt_error(ctxt, NXP_SB_MGMT_ERR_RESULT_FAILED);
		}
	}

	return nxp_sb_mgmt_result_read(ctxt);
}

/* clang-format would move the opening braces, which checkpatch rejects. */
/* clang-format off */
static const struct mgmt_handler nxp_sb_mgmt_handlers[] = {
	[NXP_SB_MGMT_ID_STATUS] = {
		.mh_read = nxp_sb_mgmt_status,
		.mh_write = NULL,
	},
	[NXP_SB_MGMT_ID_UPLOAD] = {
		.mh_read = NULL,
		.mh_write = nxp_sb_mgmt_upload,
	},
	[NXP_SB_MGMT_ID_ERASE] = {
		.mh_read = NULL,
		.mh_write = nxp_sb_mgmt_erase,
	},
	[NXP_SB_MGMT_ID_COMMIT] = {
		.mh_read = NULL,
		.mh_write = nxp_sb_mgmt_commit,
	},
	[NXP_SB_MGMT_ID_RESULT] = {
		.mh_read = nxp_sb_mgmt_result_read,
		.mh_write = nxp_sb_mgmt_result_write,
	},
};
/* clang-format on */

static struct mgmt_group nxp_sb_mgmt_group = {
	.mg_handlers = (struct mgmt_handler *)nxp_sb_mgmt_handlers,
	.mg_handlers_count = ARRAY_SIZE(nxp_sb_mgmt_handlers),
	.mg_group_id = NXP_SB_MGMT_GROUP_ID,
#ifdef CONFIG_MCUMGR_GRP_ENUM_DETAILS_NAME
	.mg_group_name = "nxp sb",
#endif
};

static void nxp_sb_mgmt_register_group(void)
{
	mgmt_register_group(&nxp_sb_mgmt_group);
}

MCUMGR_HANDLER_DEFINE(nxp_sb_mgmt, nxp_sb_mgmt_register_group);
