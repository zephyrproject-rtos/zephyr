/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Hand slot 1 to the NXP boot ROM when it is selected for the next boot.
 *
 * boot_set_next_slot() calls the hook below when a client selects slot 1, for a test or
 * permanently. The hook asks the boot ROM to install the container in slot 1 at the next reset.
 * With CONFIG_MCUBOOT_IMG_MANAGER_NXP_ROM_MCUMGR this file also checks the first chunk of each
 * MCUmgr upload and drops a boot ROM request that has not run yet when a new upload starts. The
 * SoC implements the functions of zephyr/dfu/nxp_rom_img_install.h for its boot ROM.
 */

#include <zephyr/init.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/dfu/nxp_rom_img_install.h>
#include <zephyr/storage/flash_map.h>

#if defined(CONFIG_MCUBOOT_IMG_MANAGER_NXP_ROM_MCUMGR)
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt_callbacks.h>
#endif

#include <errno.h>

static void nxp_rom_boot_requested(uint8_t area_id, bool active, bool confirm)
{
	ARG_UNUSED(confirm);

	if (!active && area_id == PARTITION_ID(slot1_partition)) {
		(void)nxp_rom_img_install_arm();
	}
}

static struct mcuboot_img_manager_hook nxp_rom_hook = {
	.boot_requested = nxp_rom_boot_requested,
};

#if defined(CONFIG_MCUBOOT_IMG_MANAGER_NXP_ROM_MCUMGR)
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

	default:
		break;
	}

	return MGMT_CB_OK;
}

static struct mgmt_callback img_callback = {
	.callback = img_event,
	.event_id = MGMT_EVT_OP_IMG_MGMT_DFU_STARTED | MGMT_EVT_OP_IMG_MGMT_DFU_CHUNK,
};
#endif /* CONFIG_MCUBOOT_IMG_MANAGER_NXP_ROM_MCUMGR */

static int nxp_rom_img_install_hooks_init(void)
{
	mcuboot_img_manager_hook_register(&nxp_rom_hook);
#if defined(CONFIG_MCUBOOT_IMG_MANAGER_NXP_ROM_MCUMGR)
	mgmt_callback_register(&img_callback);
#endif

	return 0;
}

SYS_INIT(nxp_rom_img_install_hooks_init, POST_KERNEL, 999);
