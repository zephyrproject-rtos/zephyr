/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <string.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/minmax.h>

#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/smp/smp.h>
#include <zephyr/mgmt/mcumgr/mgmt/handlers.h>
#include <zephyr/mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt.h>

#include <mgmt/mcumgr/util/zcbor_bulk.h>
#include <mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt_priv.h>

#ifdef CONFIG_MCUMGR_MGMT_NOTIFICATION_HOOKS
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <mgmt/mcumgr/transport/smp_internal.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mcumgr_flash_img_img_mgmt_grp, CONFIG_MCUMGR_GRP_FLASH_IMG_LOG_LEVEL);

struct img_mgmt_state g_img_mgmt_state;

/*
 * Translates Flash Image management codes to Image management codes
 */
static enum img_mgmt_err_code_t img_mgmt_translate_error_code(enum flash_img_mgmt_err_code_t err)
{
	switch (err) {
	case FLASH_IMG_MGMT_ERR_OK:
		return IMG_MGMT_ERR_OK;
	case FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED:
		return IMG_MGMT_ERR_FLASH_OPEN_FAILED;
	case FLASH_IMG_MGMT_ERR_FLASH_READ_FAILED:
		return IMG_MGMT_ERR_FLASH_READ_FAILED;
	case FLASH_IMG_MGMT_ERR_FLASH_WRITE_FAILED:
	case FLASH_IMG_MGMT_ERR_MISMATCH:
		/* img_mgmt reports failed verification as a write failure */
		return IMG_MGMT_ERR_FLASH_WRITE_FAILED;
	case FLASH_IMG_MGMT_ERR_FLASH_ERASE_FAILED:
		return IMG_MGMT_ERR_FLASH_ERASE_FAILED;
	case FLASH_IMG_MGMT_ERR_FLASH_AREA_DEVICE_NULL:
		return IMG_MGMT_ERR_FLASH_AREA_DEVICE_NULL;
	case FLASH_IMG_MGMT_ERR_INVALID_PAGE_OFFSET:
		return IMG_MGMT_ERR_INVALID_PAGE_OFFSET;
	case FLASH_IMG_MGMT_ERR_READ_ONLY_PARTITION:
	case FLASH_IMG_MGMT_ERR_INVALID_PARTITION:
	case FLASH_IMG_MGMT_ERR_UNEXPECTED_PARTITION:
		/* Partitions are exposed as slots */
		return IMG_MGMT_ERR_INVALID_SLOT;
	case FLASH_IMG_MGMT_ERR_INVALID_OFFSET:
	case FLASH_IMG_MGMT_ERR_UNEXPECTED_OFFSET:
		return IMG_MGMT_ERR_INVALID_OFFSET;
	case FLASH_IMG_MGMT_ERR_INVALID_LENGTH:
	case FLASH_IMG_MGMT_ERR_UNEXPECTED_LENGTH:
		return IMG_MGMT_ERR_INVALID_LENGTH;
	case FLASH_IMG_MGMT_ERR_INVALID_IMAGE_TOO_LARGE:
		return IMG_MGMT_ERR_INVALID_IMAGE_TOO_LARGE;
	case FLASH_IMG_MGMT_ERR_INVALID_IMAGE_DATA_OVERRUN:
		return IMG_MGMT_ERR_INVALID_IMAGE_DATA_OVERRUN;
	case FLASH_IMG_MGMT_ERR_INVALID_STATE:
		/* Another operation already owns the flash */
		return IMG_MGMT_ERR_FLASH_CONTEXT_ALREADY_SET;
	case FLASH_IMG_MGMT_ERR_UNKNOWN:
	case FLASH_IMG_MGMT_ERR_NO_IMAGE_DATA:
	default:
		return IMG_MGMT_ERR_UNKNOWN;
	}
}

/*
 * Resets upload status to defaults (no upload in progress)
 */
static void img_mgmt_reset_upload(void)
{
	flash_img_mgmt_take_lock();
	memset(&g_img_mgmt_state, 0, sizeof(g_img_mgmt_state));
	g_img_mgmt_state.area_id = -1;
	flash_img_mgmt_release_lock();
}

/**
 * Command handler: image erase
 */
static int img_mgmt_erase(struct smp_streamer *ctxt)
{
	int rc;
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	bool ok;
	uint32_t slot;
	size_t decoded = 0;

	struct zcbor_map_decode_key_val image_erase_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("slot", zcbor_uint32_decode, &slot),
	};

	ok = zcbor_map_decode_bulk(zsd, image_erase_decode,
		ARRAY_SIZE(image_erase_decode), &decoded) == 0;

	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	/* Operator order is important here */
	if (decoded == 0 || slot >= flash_img_mgmt_entry_cnt
	    || flash_img_mgmt_entries[slot].fa == NULL) {
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_IMAGE, IMG_MGMT_ERR_INVALID_SLOT);
		return MGMT_ERR_EOK;
	}

	flash_img_mgmt_take_lock();

	rc = img_mgmt_translate_error_code(flash_img_mgmt_erase_slot(slot));
	img_mgmt_reset_upload();

	if (rc != 0) {
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_IMAGE, rc);
		goto end;
	}

	if (IS_ENABLED(CONFIG_MCUMGR_SMP_LEGACY_RC_BEHAVIOUR)) {
		if (!zcbor_tstr_put_lit(zse, "rc") || !zcbor_int32_put(zse, 0)) {
			flash_img_mgmt_release_lock();
			return MGMT_ERR_EMSGSIZE;
		}
	}

end:
	flash_img_mgmt_release_lock();

	return MGMT_ERR_EOK;
}

/**
 * Command handler: image slot info
 */
static int img_mgmt_slot_info(struct smp_streamer *ctxt)
{
	const struct flash_area *fa;
	int rc;
	zcbor_state_t *zse = ctxt->writer->zs;
	bool ok;

	flash_img_mgmt_take_lock();

	ok = zcbor_tstr_put_lit(zse, "images") &&
	     zcbor_list_start_encode(zse, flash_img_mgmt_entry_cnt);

	for (size_t i = 0; ok && i < flash_img_mgmt_entry_cnt; i++) {
		if (flash_img_mgmt_entries[i].fa == NULL) {
			continue;
		}

		rc = flash_area_open(i, &fa);
		if (rc != 0) {
			LOG_ERR("Failed to open flash area ID %zu: %d", i, rc);
			continue;
		}

		ok = zcbor_map_start_encode(zse, 4) &&
			zcbor_tstr_put_lit(zse, "image") &&
			zcbor_uint32_put(zse, (uint32_t)(i)) &&
			zcbor_tstr_put_lit(zse, "slots") &&
			zcbor_list_start_encode(zse, 4);

		if (!ok) {
			goto finish;
		}

		ok = zcbor_map_start_encode(zse, 4) &&
		     zcbor_tstr_put_lit(zse, "slot") &&
		     zcbor_uint32_put(zse, (uint32_t)(i));

		if (!ok) {
			goto finish;
		}

		if (sizeof(fa->fa_size) == sizeof(uint64_t)) {
			ok = zcbor_tstr_put_lit(zse, "size") &&
				zcbor_uint64_put(zse, fa->fa_size);
		} else {
			ok = zcbor_tstr_put_lit(zse, "size") &&
				zcbor_uint32_put(zse, fa->fa_size);
		}

		flash_area_close(fa);

		if (!ok) {
			goto finish;
		}

		ok = zcbor_tstr_put_lit(zse, "upload_image_id") &&
			zcbor_uint32_put(zse, (i));

		if (!ok) {
			goto finish;
		}

		ok = zcbor_map_end_encode(zse, 4) &&
		     zcbor_list_end_encode(zse, 4) &&
		     zcbor_map_end_encode(zse, 4);

		if (!ok) {
			goto finish;
		}
	}

	ok = zcbor_list_end_encode(zse, flash_img_mgmt_entry_cnt);

finish:
	flash_img_mgmt_release_lock();

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

static int img_mgmt_upload_good_rsp(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	bool ok = true;

	if (IS_ENABLED(CONFIG_MCUMGR_SMP_LEGACY_RC_BEHAVIOUR)) {
		ok = zcbor_tstr_put_lit(zse, "rc")		&&
		     zcbor_int32_put(zse, MGMT_ERR_EOK);
	}

	ok = ok && zcbor_tstr_put_lit(zse, "off")		&&
		   zcbor_size_put(zse, g_img_mgmt_state.off);

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

/**
 * Verifies an upload request and indicates the actions that should be taken
 * during processing of the request.  This is a "read only" function in the
 * sense that it doesn't write anything to flash and doesn't modify any global
 * variables.
 *
 * @param req		The upload request to inspect.
 * @param action	On success, gets populated with information about how to
 *                      process the request.
 *
 * @return 0 if processing should occur;
 *           A MGMT_ERR code if an error response should be sent instead.
 */
static int img_mgmt_upload_inspect(const struct img_mgmt_upload_req *req,
			    struct img_mgmt_upload_action *action)
{
	uint32_t align;
	int rc;

	memset(action, 0, sizeof(*action));

	if (req->off == SIZE_MAX) {
		/* Request did not include an `off` field. */
		IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action, img_mgmt_err_str_hdr_malformed);
		LOG_DBG("Request did not include an `off` field");
		return IMG_MGMT_ERR_INVALID_OFFSET;
	}

	/* First upload chunk. */
	if (req->off == 0) {
		const struct flash_area *fa;

		if (req->image == UINT32_MAX) {
			/* Request did not include a `image` field. */
			IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action, img_mgmt_err_str_hdr_malformed);
			LOG_DBG("Request did not include a `image` field");
			return IMG_MGMT_ERR_ACTIVE_SLOT_NOT_KNOWN;
		}

		if (req->size == SIZE_MAX) {
			/* Request did not include a `len` field. */
			IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action, img_mgmt_err_str_hdr_malformed);
			LOG_DBG("Request did not include a `len` field");
			return IMG_MGMT_ERR_INVALID_LENGTH;
		}

		action->size = req->size;
		action->area_id = req->image;
		/* Operator order is important here */
		if (action->area_id >= flash_img_mgmt_entry_cnt
		    || flash_img_mgmt_entries[action->area_id].fa == NULL) {
			/* No slot available to upload to */
			IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action, img_mgmt_err_str_no_slot);
			LOG_DBG("No slot available to upload to");
			return IMG_MGMT_ERR_NO_FREE_SLOT;
		}

		rc = flash_area_open(action->area_id, &fa);
		if (rc != 0) {
			IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action,
				img_mgmt_err_str_flash_open_failed);
			LOG_DBG("Failed to open flash area ID %d: %d", action->area_id, rc);
			return IMG_MGMT_ERR_FLASH_OPEN_FAILED;
		}

		/* Check that the area is of sufficient size to store the new image */
		if (req->size > fa->fa_size) {
			IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action,
				img_mgmt_err_str_image_too_large);
			flash_area_close(fa);
			LOG_DBG("Upload too large for slot: %zu > %zu", req->size,
				fa->fa_size);
			return IMG_MGMT_ERR_INVALID_IMAGE_TOO_LARGE;
		}

		flash_area_close(fa);
	} else {
		/* Continuation of upload. */
		action->area_id = g_img_mgmt_state.area_id;
		action->size = g_img_mgmt_state.size;

		if (req->off != g_img_mgmt_state.off) {
			/*
			 * Invalid offset. Drop the data, and respond with the offset we're
			 * expecting data for.
			 */
			LOG_DBG("Invalid offset: %zu, expected: %zu", req->off,
				g_img_mgmt_state.off);
			return IMG_MGMT_ERR_OK;
		}
	}

	if ((req->off + req->img_data.len) > action->size) {
		/* Data overrun, the amount of data written would be more than the size
		 * of the image that the client originally sent
		 */
		IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action, img_mgmt_err_str_data_overrun);
		LOG_DBG("Data overrun: %zu + %zu > %llu", req->off, req->img_data.len,
			action->size);
		return IMG_MGMT_ERR_INVALID_IMAGE_DATA_OVERRUN;
	}

	action->write_bytes = req->img_data.len;

	/* Only the last chunk may be unaligned, the client resends what is left out */
	if (req->img_data.len != 0 && req->off + req->img_data.len != action->size) {
		rc = flash_img_mgmt_get_align(action->area_id, &align);
		if (rc != 0) {
			return img_mgmt_translate_error_code(rc);
		}

		action->write_bytes -= action->write_bytes % align;
		if (action->write_bytes == 0) {
			LOG_DBG("Too little data to proceed");
			return IMG_MGMT_ERR_INVALID_LENGTH;
		}
	}

	action->proceed = true;
	IMG_MGMT_UPLOAD_ACTION_SET_RC_RSN(action, NULL);

	return IMG_MGMT_ERR_OK;
}

/**
 * Command handler: image upload
 */
static int img_mgmt_upload(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	bool ok;
	size_t decoded = 0;
	struct img_mgmt_upload_req req = {
		.off = SIZE_MAX,
		.size = SIZE_MAX,
		.img_data = { 0 },
		.data_sha = { 0 },
		.upgrade = false,
		.image = UINT32_MAX,
	};
	int rc;
	struct img_mgmt_upload_action action;
	bool reset = false;

#if defined(CONFIG_MCUMGR_GRP_FLASH_IMG_UPLOAD_CHECK_HOOK)
	enum mgmt_cb_return status;
#endif

#if defined(CONFIG_MCUMGR_GRP_FLASH_IMG_UPLOAD_CHECK_HOOK) ||	\
defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
	int32_t err_rc;
	uint16_t err_group;
#endif

	struct zcbor_map_decode_key_val image_upload_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("image", zcbor_uint32_decode, &req.image),
		ZCBOR_MAP_DECODE_KEY_DECODER("data", zcbor_bstr_decode, &req.img_data),
		ZCBOR_MAP_DECODE_KEY_DECODER("len", zcbor_size_decode, &req.size),
		ZCBOR_MAP_DECODE_KEY_DECODER("off", zcbor_size_decode, &req.off),
	};

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
	struct mgmt_evt_op_cmd_arg cmd_status_arg = {
		.group = MGMT_GROUP_ID_IMAGE,
		.id = IMG_MGMT_ID_UPLOAD,
	};
#endif

#if defined(CONFIG_MCUMGR_GRP_FLASH_IMG_UPLOAD_CHECK_HOOK)
	struct img_mgmt_upload_check upload_check_data = {
		.action = &action,
		.req = &req,
	};
#endif

	ok = zcbor_map_decode_bulk(zsd, image_upload_decode,
		ARRAY_SIZE(image_upload_decode), &decoded) == 0;

	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	flash_img_mgmt_take_lock();

	/* Determine what actions to take as a result of this request. */
	rc = img_mgmt_upload_inspect(&req, &action);
	if (rc != 0) {
		MGMT_CTXT_SET_RC_RSN(ctxt, IMG_MGMT_UPLOAD_ACTION_RC_RSN(&action));
		LOG_DBG("Image upload inspect failed: %d", rc);
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_IMAGE, rc);
		goto end;
	}

	if (!action.proceed) {
		/* Request specifies incorrect offset.  Respond with a success code and
		 * the correct offset.
		 */
		rc = img_mgmt_upload_good_rsp(ctxt);
		flash_img_mgmt_release_lock();
		return rc;
	}

#if defined(CONFIG_MCUMGR_GRP_FLASH_IMG_UPLOAD_CHECK_HOOK)
	/* Request is valid.  Give the application a chance to reject this upload
	 * request.
	 */
	status = mgmt_callback_notify(MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK, &upload_check_data,
				      sizeof(upload_check_data), &err_rc, &err_group);

	if (status != MGMT_CB_OK) {
		if (status == MGMT_CB_ERROR_RC) {
			rc = err_rc;
			ok = zcbor_tstr_put_lit(zse, "rc")	&&
			     zcbor_int32_put(zse, rc);
		} else {
			ok = smp_add_cmd_err(zse, err_group, (uint16_t)err_rc);
		}

		goto end;
	}
#endif

	/* Remember flash area ID and image size for subsequent upload requests. */
	g_img_mgmt_state.area_id = action.area_id;
	g_img_mgmt_state.size = action.size;

	if (req.off == 0) {
		g_img_mgmt_state.off = 0;

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
		cmd_status_arg.status = IMG_MGMT_ID_UPLOAD_STATUS_START;
#endif
		rc = img_mgmt_translate_error_code(
			flash_img_mgmt_erase_data(g_img_mgmt_state.area_id, req.off,
						  g_img_mgmt_state.size));
		if (rc != 0) {
			/* Erase failed, currently not able to recover from this */
#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
			cmd_status_arg.status = IMG_MGMT_ID_UPLOAD_STATUS_COMPLETE;
#endif
			reset = true;

			LOG_ERR("Irrecoverable error: erase failed: %d", rc);

			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_IMAGE, rc);
			goto end;
		}
	} else {
#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
		cmd_status_arg.status = IMG_MGMT_ID_UPLOAD_STATUS_ONGOING;
#endif
	}

	/* Write the image data to flash. */
	if (req.img_data.len != 0) {

		rc = img_mgmt_translate_error_code(
			flash_img_mgmt_write_data(g_img_mgmt_state.area_id,
						  req.off, req.img_data.value, action.write_bytes));
		if (rc == 0) {
			g_img_mgmt_state.off += action.write_bytes;
		} else {
			/* Write failed, currently not able to recover from this */
#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
			cmd_status_arg.status = IMG_MGMT_ID_UPLOAD_STATUS_COMPLETE;
#endif
			reset = true;

			LOG_ERR("Irrecoverable error: flash write failed: %d", rc);

			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_IMAGE, rc);
			goto end;
		}

		if (g_img_mgmt_state.off == g_img_mgmt_state.size) {
			/* Done */
			reset = true;
		}
	}
end:

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
	(void)mgmt_callback_notify(MGMT_EVT_OP_CMD_STATUS, &cmd_status_arg,
				   sizeof(cmd_status_arg), &err_rc, &err_group);
#endif

	if (rc != 0) {
		img_mgmt_reset_upload();
	} else {
		rc = img_mgmt_upload_good_rsp(ctxt);
		if (reset) {
			/* Reset the upload state struct back to default */
			img_mgmt_reset_upload();
		}
	}

	flash_img_mgmt_release_lock();

	if (!ok) {
		return MGMT_ERR_EMSGSIZE;
	}

	return MGMT_ERR_EOK;
}

static int img_mgmt_state_read(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	const char *label_src;
	bool ok;

	ok = zcbor_tstr_put_lit(zse, "images") &&
	     zcbor_list_start_encode(zse, 2 * flash_img_mgmt_entry_cnt);

	for (size_t i = 0; ok && i < flash_img_mgmt_entry_cnt; i++) {
		if (flash_img_mgmt_entries[i].fa == NULL) {
			continue;
		}

		label_src = flash_area_label(flash_img_mgmt_entries[i].fa);
		if (label_src == NULL) {
			/* No labels? */
			if (flash_img_mgmt_entries[i].labels == NULL) {
				label_src = "NOLABEL";
			} else {
				label_src = flash_img_mgmt_entries[i].labels[0];
			}
		}

		ok = zcbor_map_start_encode(zse, 4) &&
			zcbor_tstr_put_lit(zse, "slot") &&
			zcbor_uint32_put(zse, i) &&
			zcbor_tstr_put_lit(zse, "version") &&
			zcbor_tstr_put_term(zse, label_src, IMG_MGMT_VER_MAX_STR_LEN);
		ok = ok && zcbor_map_end_encode(zse, 4);
	}

	ok = ok && zcbor_list_end_encode(zse, 2 * flash_img_mgmt_entry_cnt);

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

static const struct mgmt_handler img_mgmt_handlers[] = {
	[IMG_MGMT_ID_STATE] = {
		.mh_read = img_mgmt_state_read,
		.mh_write = NULL
	},
	[IMG_MGMT_ID_UPLOAD] = {
		.mh_read = NULL,
		.mh_write = img_mgmt_upload
	},
	[IMG_MGMT_ID_ERASE] = {
		.mh_read = NULL,
		.mh_write = img_mgmt_erase
	},
	[IMG_MGMT_ID_SLOT_INFO] = {
		.mh_read = img_mgmt_slot_info,
		.mh_write = NULL
	},
};

#define IMG_MGMT_HANDLER_CNT ARRAY_SIZE(img_mgmt_handlers)

static struct mgmt_group img_mgmt_group = {
	.mg_handlers = (struct mgmt_handler *)img_mgmt_handlers,
	.mg_handlers_count = IMG_MGMT_HANDLER_CNT,
	.mg_group_id = MGMT_GROUP_ID_IMAGE,
#ifdef CONFIG_MCUMGR_GRP_ENUM_DETAILS_NAME
	.mg_group_name = "img mgmt",
#endif
};

static void img_mgmt_register_group(void)
{
	mgmt_register_group(&img_mgmt_group);
}

MCUMGR_HANDLER_DEFINE(img_mgmt, img_mgmt_register_group);
