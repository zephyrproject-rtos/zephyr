/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/minmax.h>

#include <zcbor_decode.h>
#include <zcbor_encode.h>

#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/smp/smp.h>
#include <zephyr/mgmt/mcumgr/mgmt/handlers.h>
#include <zephyr/mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt.h>

#include <mgmt/mcumgr/util/zcbor_bulk.h>
#include <mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt_priv.h>

#ifdef CONFIG_MCUMGR_MGMT_NOTIFICATION_HOOKS
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <mgmt/mcumgr/transport/smp_internal.h>
#endif

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mcumgr_flash_img_mgmt_grp, CONFIG_MCUMGR_GRP_FLASH_IMG_LOG_LEVEL);

/** Represents an individual request. */
struct flash_img_mgmt_op_req {
	enum flash_img_mgmt_id_op_t op;
	uint32_t partition; /* UINT32_MAX if unspecified */
	uint32_t off; /* UINT32_MAX if unspecified */
	uint32_t size; /* UINT32_MAX if unspecified */
	struct zcbor_string data; /* Only used for write */
};

/** Global state for the partition management. */
struct flash_img_mgmt_state {
	/** Ongoing operation */
	enum flash_img_mgmt_id_op_t op;
	/** Flash partition being touched. */
	uint32_t partition;
	/** Flash offset of next chunk. */
	uint32_t off;
	/** Flash offset at the first chunk. */
	uint32_t off_start;
	/** Flash offset after the last chunk. */
	uint32_t off_end;
	/** Total size of image data. */
	uint32_t size;
};

static struct flash_img_mgmt_state g_flash_img_mgmt_state = { 0 };

#if defined(CONFIG_MCUMGR_GRP_FLASH_IMG_MUTEX)
void flash_img_mgmt_reset_op(void)
#else
static void flash_img_mgmt_reset_op(void)
#endif
{
	flash_img_mgmt_take_lock();
	memset(&g_flash_img_mgmt_state, 0, sizeof(g_flash_img_mgmt_state));
	flash_img_mgmt_release_lock();
}

/**
 * Command handler: List Partitions
 */
static int flash_img_mgmt_list(struct smp_streamer *ctxt)
{
	const struct flash_area *fa;
	const char *label_src;
	const struct device *flash_dev;
	const struct flash_parameters *fp;
	struct flash_pages_info page;
	zcbor_state_t *zse = ctxt->writer->zs;
	bool ok, has_align_erase;
	int ret;

	flash_img_mgmt_take_lock();

	ok = zcbor_tstr_put_lit(zse, "partitions") &&
	     zcbor_list_start_encode(zse, 2 * flash_img_mgmt_entry_cnt);

	for (size_t i = 0; ok && i < flash_img_mgmt_entry_cnt; i++) {
		/* Skip holes */
		if (flash_img_mgmt_entries[i].fa == NULL) {
			continue;
		}
		ret = flash_area_open(i, &fa);
		if (ret != 0) {
			LOG_ERR("Failed to open flash area ID %zu: %d", i, ret);
			continue;
		}

		has_align_erase = false;
		flash_dev = flash_area_get_device(fa);
		if (flash_dev != NULL) {
			fp = flash_get_parameters(flash_dev);
			if ((flash_params_get_erase_cap(fp) & FLASH_ERASE_C_EXPLICIT) != 0) {
				ret = flash_get_page_info_by_offs(flash_dev, fa->fa_off, &page);
				has_align_erase = ret == 0;
			}
		}

		ok = zcbor_map_start_encode(zse, has_align_erase ? 12 : 10);
		ok = ok && zcbor_tstr_put_lit(zse, "id") &&
			zcbor_uint32_put(zse, i);

		label_src = flash_area_label(fa);
		if (label_src == NULL) {
			/* No labels? */
			if (flash_img_mgmt_entries[i].labels == NULL) {
				label_src = "NOLABEL";
			} else {
				label_src = flash_img_mgmt_entries[i].labels[0];
			}
		}

		ok = ok && zcbor_tstr_put_lit(zse, "label") &&
			zcbor_tstr_put_term(zse, label_src, FLASH_IMG_MGMT_LABEL_MAX_STR_LEN);
		ok = ok && zcbor_tstr_put_lit(zse, "len") &&
			zcbor_uint32_put(zse, fa->fa_size);
		ok = ok && zcbor_tstr_put_lit(zse, "off") &&
			zcbor_uint32_put(zse, fa->fa_off);
		ok = ok && zcbor_tstr_put_lit(zse, "align") &&
			zcbor_uint32_put(zse, flash_area_align(fa));
		if (has_align_erase) {
			ok = ok && zcbor_tstr_put_lit(zse, "align_erase") &&
				zcbor_uint32_put(zse, page.size);
		}

		flash_area_close(fa);

		ok = ok && zcbor_map_end_encode(zse, has_align_erase ? 12 : 10);
	}

	ok = ok && zcbor_list_end_encode(zse, 2 * flash_img_mgmt_entry_cnt);

	flash_img_mgmt_release_lock();

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

static bool flash_img_mgmt_write_good_rsp(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	bool ok = true;

	if (IS_ENABLED(CONFIG_MCUMGR_SMP_LEGACY_RC_BEHAVIOUR)) {
		ok = zcbor_tstr_put_lit(zse, "rc") &&
		     zcbor_int32_put(zse, MGMT_ERR_EOK);
	}

	ok = ok && zcbor_tstr_put_lit(zse, "off") &&
		   zcbor_uint32_put(zse, g_flash_img_mgmt_state.off);

	return ok;
}

/**
 * Command handler: Write Image
 */
static int flash_img_mgmt_write(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	bool ok;
	size_t decoded = 0;
	uint32_t align;
	struct flash_img_mgmt_op_req req = {
		.op = FLASH_IMG_MGMT_ID_OP_WRITE,
		.partition = -1,
		.off = -1,
		.size = -1,
		.data = { 0 },
	};
	int ret;
	bool reset = false;

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
	int32_t err_rc = 0;
	uint16_t err_group = MGMT_GROUP_ID_FLASH_IMAGE;
#endif

	struct zcbor_map_decode_key_val image_write_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("id", zcbor_uint32_decode, &req.partition),
		ZCBOR_MAP_DECODE_KEY_DECODER("off", zcbor_uint32_decode, &req.off),
		ZCBOR_MAP_DECODE_KEY_DECODER("len", zcbor_uint32_decode, &req.size),
		ZCBOR_MAP_DECODE_KEY_DECODER("data", zcbor_bstr_decode, &req.data),
	};

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
	struct mgmt_evt_op_cmd_arg cmd_status_arg = {
		.group = MGMT_GROUP_ID_FLASH_IMAGE,
		.id = FLASH_IMG_MGMT_ID_WRITE,
	};
#endif

	ok = zcbor_map_decode_bulk(zsd, image_write_decode,
				   ARRAY_SIZE(image_write_decode), &decoded) == 0;
	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	flash_img_mgmt_take_lock();

	if (g_flash_img_mgmt_state.op != FLASH_IMG_MGMT_ID_OP_WRITE
	    && g_flash_img_mgmt_state.op != FLASH_IMG_MGMT_ID_OP_NONE) {
		LOG_DBG("Invalid state");
		ret = FLASH_IMG_MGMT_ERR_INVALID_STATE;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.off == -1) {
		LOG_DBG("Request did not include an `off` field");
		ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.partition == -1) {
		LOG_DBG("Request did not include an `id` field");
		ret = FLASH_IMG_MGMT_ERR_INVALID_PARTITION;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.size == 0) {
		LOG_DBG("Request `len` is 0");
		ret = FLASH_IMG_MGMT_ERR_INVALID_LENGTH;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.data.len == 0) {
		LOG_DBG("Request has no data");
		ret = FLASH_IMG_MGMT_ERR_NO_IMAGE_DATA;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (g_flash_img_mgmt_state.op == FLASH_IMG_MGMT_ID_OP_WRITE && req.size != -1
	    && req.off == g_flash_img_mgmt_state.off_start) {
		LOG_DBG("First chunk again, restarting");
		flash_img_mgmt_reset_op();
	}

	if (req.size == -1 && g_flash_img_mgmt_state.op != FLASH_IMG_MGMT_ID_OP_WRITE) {
		LOG_DBG("Request did not include a `size` field in the first chunk");
		ret = FLASH_IMG_MGMT_ERR_INVALID_LENGTH;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (g_flash_img_mgmt_state.op == FLASH_IMG_MGMT_ID_OP_WRITE) {
		if (req.partition != g_flash_img_mgmt_state.partition) {
			LOG_DBG("Request includes a `id` field that does not match ongoing op");
			ret = FLASH_IMG_MGMT_ERR_UNEXPECTED_PARTITION;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		if (req.size != -1 && req.size != g_flash_img_mgmt_state.size) {
			LOG_DBG("Request includes a `size` field that does not match ongoing op");
			ret = FLASH_IMG_MGMT_ERR_UNEXPECTED_LENGTH;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		if (req.off > g_flash_img_mgmt_state.off) {
			LOG_DBG("Request has an offset past the expected value");
			ret = FLASH_IMG_MGMT_ERR_UNEXPECTED_OFFSET;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		} else if (req.off < g_flash_img_mgmt_state.off_start) {
			LOG_DBG("Request has an offset before the start of the ongoing op");
			ret = FLASH_IMG_MGMT_ERR_UNEXPECTED_OFFSET;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		} else if (req.off < g_flash_img_mgmt_state.off) {
			LOG_DBG("Lost a response, sending correct offset");
			ret = 0;
			goto end;
		}
	}

	if (g_flash_img_mgmt_state.op != FLASH_IMG_MGMT_ID_OP_WRITE) {
		/* Operator order is important here */
		if (req.partition >= flash_img_mgmt_entry_cnt
		    || flash_img_mgmt_entries[req.partition].fa == NULL) {
			LOG_DBG("Partition ID is invalid (%u)", req.partition);
			ret = FLASH_IMG_MGMT_ERR_INVALID_PARTITION;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		if (flash_img_mgmt_entries[req.partition].fa->fa_size < req.off) {
			LOG_DBG("Offset is invalid for partition (%u)", req.off);
			ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		if (flash_img_mgmt_entries[req.partition].fa->fa_size - req.off < req.size) {
			LOG_DBG("Size is too large for partition (%u)", req.size);
			ret = FLASH_IMG_MGMT_ERR_INVALID_IMAGE_TOO_LARGE;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		ret = flash_img_mgmt_get_align(req.partition, &align);
		if (ret != 0) {
			LOG_DBG("Failed to get alignment: %d", ret);
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		if (req.off % align != 0) {
			LOG_DBG("Alignment is invalid for partition (%u)", req.off);
			ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
		g_flash_img_mgmt_state.partition = req.partition;
		g_flash_img_mgmt_state.size = req.size;
		g_flash_img_mgmt_state.off = req.off;
		g_flash_img_mgmt_state.off_start = req.off;
		g_flash_img_mgmt_state.off_end = req.off + req.size;
		g_flash_img_mgmt_state.op = req.op;

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
		cmd_status_arg.status = FLASH_IMG_MGMT_ID_OP_STATUS_START;
#endif
		ret = flash_img_mgmt_erase_data(req.partition, req.off,
						req.size);
		if (ret != 0) {
#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
			cmd_status_arg.status = FLASH_IMG_MGMT_ID_OP_STATUS_COMPLETE;
#endif
			reset = true;

			LOG_ERR("Irrecoverable error: erase failed: %d", ret);
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
	} else {
#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
		cmd_status_arg.status = FLASH_IMG_MGMT_ID_OP_STATUS_ONGOING;
#endif
		ret = flash_img_mgmt_get_align(req.partition, &align);
		if (ret != 0) {
			LOG_DBG("Failed to get alignment: %d", ret);
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
	}

	if (g_flash_img_mgmt_state.off + req.data.len != g_flash_img_mgmt_state.off_end) {
		req.data.len = req.data.len - req.data.len % align;
		if (req.data.len == 0) {
			LOG_DBG("Too little data to proceed");
			ret = FLASH_IMG_MGMT_ERR_INVALID_LENGTH;
			ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
			goto end;
		}
	}
	/* Write the image data to flash. */
	if (req.off + req.data.len > g_flash_img_mgmt_state.off_end) {
		LOG_DBG("Too much data!");
		ret = FLASH_IMG_MGMT_ERR_INVALID_IMAGE_DATA_OVERRUN;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}
	ret = flash_img_mgmt_write_data(req.partition, req.off, req.data.value, req.data.len);
	if (ret == 0) {
		g_flash_img_mgmt_state.off += req.data.len;
	} else {
#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
		cmd_status_arg.status = FLASH_IMG_MGMT_ID_OP_STATUS_COMPLETE;
#endif
		reset = true;

		LOG_ERR("Irrecoverable error: flash write failed: %d", ret);

		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (g_flash_img_mgmt_state.off == g_flash_img_mgmt_state.off_end) {
		/* Done */
		reset = true;
	}

end:

#if defined(CONFIG_MCUMGR_SMP_COMMAND_STATUS_HOOKS)
	err_rc = ret;
	(void)mgmt_callback_notify(MGMT_EVT_OP_CMD_STATUS, &cmd_status_arg,
				   sizeof(cmd_status_arg), &err_rc, &err_group);
#endif

	if (ret != 0) {
		flash_img_mgmt_reset_op();
	} else {
		ok = flash_img_mgmt_write_good_rsp(ctxt);
		if (reset) {
			/* Reset the upload state struct back to default */
			flash_img_mgmt_reset_op();
		}
	}

	flash_img_mgmt_release_lock();

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

/**
 * Command handler: Read flash image
 */
static int flash_img_mgmt_read(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	bool ok;
	int ret;
	size_t decoded = 0;
	size_t chunk, remain;
	struct flash_img_mgmt_op_req req = {
		.op = FLASH_IMG_MGMT_ID_OP_READ,
		.partition = -1,
		.off = -1,
	};
	struct zcbor_map_decode_key_val image_read_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("id", zcbor_uint32_decode, &req.partition),
		ZCBOR_MAP_DECODE_KEY_DECODER("off", zcbor_uint32_decode, &req.off),
	};

	ok = zcbor_map_decode_bulk(zsd, image_read_decode,
				   ARRAY_SIZE(image_read_decode), &decoded) == 0;
	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	flash_img_mgmt_take_lock();

	if (g_flash_img_mgmt_state.op != FLASH_IMG_MGMT_ID_OP_NONE) {
		LOG_DBG("Invalid state");
		ret = FLASH_IMG_MGMT_ERR_INVALID_STATE;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.off == -1) {
		LOG_DBG("Request did not include an `off` field");
		ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.partition == -1) {
		LOG_DBG("Request did not include an `id` field");
		ret = FLASH_IMG_MGMT_ERR_INVALID_PARTITION;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	/* Operator order is important here */
	if (req.partition >= flash_img_mgmt_entry_cnt
	    || flash_img_mgmt_entries[req.partition].fa == NULL) {
		LOG_DBG("Partition ID is invalid (%u)", req.partition);
		ret = FLASH_IMG_MGMT_ERR_INVALID_PARTITION;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (flash_img_mgmt_entries[req.partition].fa->fa_size < req.off) {
		LOG_DBG("Offset is invalid for partition (%u)", req.off);
		ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	} else if (flash_img_mgmt_entries[req.partition].fa->fa_size == req.off) {
		LOG_DBG("Read failed: No data to read");
		ret = FLASH_IMG_MGMT_ERR_NO_IMAGE_DATA;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	chunk = MIN(flash_img_mgmt_entries[req.partition].fa->fa_size - req.off,
		    sizeof(flash_img_mgmt_data_buffer));
	ret = flash_img_mgmt_read_data(req.partition, req.off, flash_img_mgmt_data_buffer, chunk);
	if (ret != 0) {
		LOG_ERR("Read failed: %d", ret);
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (IS_ENABLED(CONFIG_MCUMGR_SMP_LEGACY_RC_BEHAVIOUR)) {
		ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, MGMT_ERR_EOK);
	}

	ok = ok && zcbor_tstr_put_lit(zse, "off") && zcbor_uint32_put(zse, req.off) &&
	     zcbor_tstr_put_lit(zse, "data");
	if (!ok) {
		goto end;
	}

	remain = zcbor_remaining_str_len(zse);
	/* Check for terminator space and at least 1 byte of data */
	if (remain <= 1U) {
		ok = false;
		goto end;
	}

	chunk = MIN(remain - 1U, chunk);
	ok = zcbor_bstr_encode_ptr(zse, flash_img_mgmt_data_buffer, chunk);

end:
	flash_img_mgmt_release_lock();

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

/**
 * Command handler: Erase flash partition
 */
static int flash_img_mgmt_erase(struct smp_streamer *ctxt)
{
	zcbor_state_t *zse = ctxt->writer->zs;
	zcbor_state_t *zsd = ctxt->reader->zs;
	bool ok;
	int ret;
	size_t decoded = 0;
	off_t page_offset_start, page_offset_end;
	const struct device *flash_dev;
	struct flash_img_mgmt_op_req req = {
		.op = FLASH_IMG_MGMT_ID_OP_ERASE,
		.partition = -1,
		.off = -1,
		.size = -1,
	};
	struct zcbor_map_decode_key_val image_erase_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("id", zcbor_uint32_decode, &req.partition),
		ZCBOR_MAP_DECODE_KEY_DECODER("off", zcbor_uint32_decode, &req.off),
		ZCBOR_MAP_DECODE_KEY_DECODER("len", zcbor_uint32_decode, &req.size),
	};

	ok = zcbor_map_decode_bulk(zsd, image_erase_decode,
				   ARRAY_SIZE(image_erase_decode), &decoded) == 0;
	if (!ok) {
		return MGMT_ERR_EINVAL;
	}

	flash_img_mgmt_take_lock();

	if (g_flash_img_mgmt_state.op != FLASH_IMG_MGMT_ID_OP_NONE) {
		LOG_DBG("Invalid state");
		ret = FLASH_IMG_MGMT_ERR_INVALID_STATE;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.partition == -1) {
		LOG_DBG("Request did not include an `id` field");
		ret = FLASH_IMG_MGMT_ERR_INVALID_PARTITION;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	/* Operator order is important here */
	if (req.partition >= flash_img_mgmt_entry_cnt
	    || flash_img_mgmt_entries[req.partition].fa == NULL) {
		LOG_DBG("Partition ID is invalid (%u)", req.partition);
		ret = FLASH_IMG_MGMT_ERR_INVALID_PARTITION;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.off != -1 && flash_img_mgmt_entries[req.partition].fa->fa_size < req.off) {
		LOG_DBG("Offset is invalid for partition (%u)", req.off);
		ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	} else if (flash_img_mgmt_entries[req.partition].fa->fa_size == req.off) {
		LOG_DBG("No data to erase");
		ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	} else if (req.off == -1) {
		req.off = 0;
	} else {
		/* All cases are handled */
	}

	if (req.size == 0) {
		LOG_DBG("Request `len` is 0");
		ret = FLASH_IMG_MGMT_ERR_INVALID_LENGTH;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (req.size != -1
	    && flash_img_mgmt_entries[req.partition].fa->fa_size - req.off < req.size) {
		LOG_DBG("Size is too large for partition (%u)", req.size);
		ret = FLASH_IMG_MGMT_ERR_INVALID_IMAGE_TOO_LARGE;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	} else if (req.size == -1) {
		req.size = flash_img_mgmt_entries[req.partition].fa->fa_size - req.off;
	} else {
		/* All cases are handled */
	}

	/* Check alignment */
	flash_dev = flash_area_get_device(flash_img_mgmt_entries[req.partition].fa);
	if (flash_dev == NULL) {
		LOG_DBG("Flash device is null");
		ret = FLASH_IMG_MGMT_ERR_FLASH_AREA_DEVICE_NULL;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	ret = flash_img_mgmt_get_erase_pages(flash_dev, &page_offset_start, &page_offset_end,
		(off_t)(req.off + flash_img_mgmt_entries[req.partition].fa->fa_off), req.size);
	if (ret != 0) {
		LOG_DBG("Invalid page offset");
		ret = FLASH_IMG_MGMT_ERR_INVALID_PAGE_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	page_offset_start -= (off_t)flash_img_mgmt_entries[req.partition].fa->fa_off;
	page_offset_end -= (off_t)flash_img_mgmt_entries[req.partition].fa->fa_off;

	if (page_offset_start != (off_t)req.off) {
		LOG_DBG("Bad offset alignment for erase");
		ret = FLASH_IMG_MGMT_ERR_INVALID_OFFSET;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (page_offset_end != (off_t)(req.off + req.size)) {
		LOG_DBG("Bad size alignment for erase");
		ret = FLASH_IMG_MGMT_ERR_INVALID_LENGTH;
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	ret = flash_img_mgmt_erase_data(req.partition, req.off, req.size);
	if (ret != 0) {
		LOG_ERR("erase failed: %d", ret);
		ok = smp_add_cmd_err(zse, MGMT_GROUP_ID_FLASH_IMAGE, ret);
		goto end;
	}

	if (IS_ENABLED(CONFIG_MCUMGR_SMP_LEGACY_RC_BEHAVIOUR)) {
		ok = zcbor_tstr_put_lit(zse, "rc") && zcbor_int32_put(zse, MGMT_ERR_EOK);
	}
end:
	flash_img_mgmt_release_lock();

	return ok ? MGMT_ERR_EOK : MGMT_ERR_EMSGSIZE;
}

static const struct mgmt_handler flash_img_mgmt_handlers[] = {
	[FLASH_IMG_MGMT_ID_LIST] = {
		.mh_read = flash_img_mgmt_list,
		.mh_write = NULL
	},
	[FLASH_IMG_MGMT_ID_WRITE] = {
		.mh_read = NULL,
		.mh_write = flash_img_mgmt_write
	},
	[FLASH_IMG_MGMT_ID_READ] = {
		.mh_read = flash_img_mgmt_read,
		.mh_write = NULL,
	},
	[FLASH_IMG_MGMT_ID_ERASE] = {
		.mh_read = NULL,
		.mh_write = flash_img_mgmt_erase
	},
};

#define FLASH_IMG_MGMT_HANDLER_CNT ARRAY_SIZE(flash_img_mgmt_handlers)

static struct mgmt_group flash_img_mgmt_group = {
	.mg_handlers = (struct mgmt_handler *)flash_img_mgmt_handlers,
	.mg_handlers_count = FLASH_IMG_MGMT_HANDLER_CNT,
	.mg_group_id = MGMT_GROUP_ID_FLASH_IMAGE,
#ifdef CONFIG_MCUMGR_GRP_ENUM_DETAILS_NAME
	.mg_group_name = "flash img mgmt",
#endif
};

static void flash_img_mgmt_register_group(void)
{
	mgmt_register_group(&flash_img_mgmt_group);
}

MCUMGR_HANDLER_DEFINE(flash_img_mgmt, flash_img_mgmt_register_group);
