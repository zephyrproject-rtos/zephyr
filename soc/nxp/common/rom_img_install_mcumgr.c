/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Install images uploaded with the MCUmgr image group using the NXP boot ROM.
 *
 * The image group stages the upload in slot 1. This file checks the first chunk of each upload,
 * drops a boot ROM request that has not run yet when a new upload starts, and asks the boot ROM
 * to install slot 1 when a client selects it with "image test" or "image confirm". The SoC
 * implements the functions of nxp_rom_img_install.h for its boot ROM.
 */

#include <zephyr/init.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt_callbacks.h>

#include <nxp_rom_img_install.h>

#include <errno.h>

static int upload_check(const struct img_mgmt_upload_req *req)
{
	if (req->off != 0U) {
		return 0;
	}

	switch (nxp_rom_img_install_check(req->img_data.value, req->img_data.len, req->size)) {
	case 0:
	case -ENOTSUP:
		/* A container, or an application image that MCUboot installs. */
		return 0;
	case -EBUSY:
		return IMG_MGMT_ERR_NO_FREE_SLOT;
	default:
		return IMG_MGMT_ERR_INVALID_IMAGE_HEADER;
	}
}

static enum mgmt_cb_return img_event(uint32_t event, enum mgmt_cb_return prev_status, int32_t *rc,
				     uint16_t *group, bool *abort_more, void *data,
				     size_t data_size)
{
	ARG_UNUSED(prev_status);
	ARG_UNUSED(abort_more);
	ARG_UNUSED(data_size);

	switch (event) {
	case MGMT_EVT_OP_IMG_MGMT_DFU_STARTED:
		/* Slot 1 is about to be overwritten, so a request that points to it is stale. */
		nxp_rom_img_install_cancel();
		break;
	case MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK: {
		const struct img_mgmt_upload_check *check = data;
		int err = upload_check(check->req);

		if (err != 0) {
			*group = MGMT_GROUP_ID_IMAGE;
			*rc = err;
			return MGMT_CB_ERROR_ERR;
		}
		break;
	}
	case MGMT_EVT_OP_IMG_MGMT_DFU_SCHEDULED: {
		const struct img_mgmt_image_scheduled *sched = data;

		if (sched->image == 0U) {
			(void)nxp_rom_img_install_arm();
		}
		break;
	}
	default:
		break;
	}

	return MGMT_CB_OK;
}

static struct mgmt_callback img_callback = {
	.callback = img_event,
	.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STARTED | MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK |
		    MGMT_EVT_OP_IMG_MGMT_DFU_SCHEDULED,
};

static int rom_img_install_mcumgr_init(void)
{
	mgmt_callback_register(&img_callback);

	return 0;
}

SYS_INIT(rom_img_install_mcumgr_init, POST_KERNEL, 999);
