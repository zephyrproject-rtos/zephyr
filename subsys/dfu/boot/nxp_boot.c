/*
 * Copyright (c) 2017 Nordic Semiconductor ASA
 * Copyright (c) 2016-2017 Linaro Limited
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief NXP boot image manager
 *
 * Implements the API of zephyr/dfu/mcuboot.h for the modes that the NXP boot supports, which
 * are all MCUboot modes but RAM load and direct XIP, and no MCUboot at all. Images that are
 * containers for the boot ROM of an NXP SoC are handed to the boot ROM when slot 1 is selected for
 * the next boot. The SoC code implements the functions of nxp_boot_soc_*().
 */

#include <stddef.h>
#include <errno.h>
#include <string.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>

#include <zephyr/sys/__assert.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/reboot.h>

#include <bootutil/bootutil_public.h>
#include <bootutil/image.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/dfu/nxp_boot.h>

#if defined(CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR)
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt_defines.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt.h>
#include <zephyr/mgmt/mcumgr/grp/img_mgmt/img_mgmt_callbacks.h>
#endif

#include "mcuboot_priv.h"

LOG_MODULE_REGISTER(nxp_boot, CONFIG_IMG_MANAGER_LOG_LEVEL);

/* The image pair that the NXP boot manages is image 0, slot 1 is its secondary slot. */
#define IMAGE_INDEX_0 0
#define SLOT1_ID      PARTITION_ID(slot1_partition)

/* Get active partition. zephyr,code-partition chosen node must be defined */
#define ACTIVE_SLOT_FLASH_AREA_ID DT_PARTITION_ID(DT_CHOSEN(zephyr_code_partition))

/*
 * Helpers for image headers, as defined by MCUboot.
 */

/* Header: */
#define BOOT_HEADER_MAGIC_V1 0x96f3b83dU
#define BOOT_HEADER_SIZE_V1  32

/*
 * Raw (on-flash) representation of the v1 image header.
 */
struct mcuboot_v1_raw_header {
	uint32_t header_magic;
	uint32_t image_load_address;
	uint16_t header_size;
	uint16_t pad;
	uint32_t image_size;
	uint32_t image_flags;
	struct {
		uint8_t major;
		uint8_t minor;
		uint16_t revision;
		uint32_t build_num;
	} version;
	uint32_t pad2;
} __packed;

uint8_t boot_fetch_active_slot(void)
{
	return ACTIVE_SLOT_FLASH_AREA_ID;
}

int mcuboot_swap_type_multi(int image_index)
{
	return boot_swap_type_multi(image_index);
}

#if defined(CONFIG_MCUBOOT_BOOTLOADER_MODE_SWAP_USING_OFFSET)
size_t boot_get_image_start_offset(uint8_t area_id)
{
	size_t off = 0;
	const struct flash_area *fa;
	int rc;

	if (area_id != SLOT1_ID) {
		return 0;
	}

	rc = flash_area_open(area_id, &fa);
	if (rc) {
		LOG_ERR("Flash open area %u failed: %d", area_id, rc);
		return 0;
	}

	/* Need to check status from primary slot to get correct offset for secondary
	 * slot image header
	 */
	if (mcuboot_swap_type_multi(IMAGE_INDEX_0) != BOOT_SWAP_TYPE_REVERT) {
#if CONFIG_IMG_CUSTOM_SECTOR_SIZE == 0
		uint32_t num_sectors = SWAP_USING_OFFSET_SECTOR_UPDATE_BEGIN;
		struct flash_sector sector_data;

		/* For swap using offset mode, the image starts in the second sector of
		 * the upgrade slot, so apply the offset when this is needed, do this by
		 * getting information on first sector only, this is expected to return an
		 * error as there are more slots, so allow the not enough memory error
		 */
		rc = flash_area_get_sectors(area_id, &num_sectors, &sector_data);
		if ((rc != 0 && rc != -ENOMEM) ||
		    num_sectors != SWAP_USING_OFFSET_SECTOR_UPDATE_BEGIN) {
			LOG_ERR("Failed to get sector details: %d", rc);
		} else {
			off = sector_data.fs_size;
		}
#else
		off = CONFIG_IMG_CUSTOM_SECTOR_SIZE;
#endif
	}

	flash_area_close(fa);
	LOG_DBG("Start offset for area %u: 0x%x", area_id, off);

	return off;
}
#endif /* CONFIG_MCUBOOT_BOOTLOADER_MODE_SWAP_USING_OFFSET */

static int boot_read_v1_header(uint8_t area_id, struct mcuboot_v1_raw_header *v1_raw)
{
	const struct flash_area *fa;
	int rc;
	size_t off = boot_get_image_start_offset(area_id);

	rc = flash_area_open(area_id, &fa);
	if (rc) {
		return rc;
	}

	/*
	 * Read and validty-check the raw header.
	 */
	rc = flash_area_read(fa, off, v1_raw, sizeof(*v1_raw));
	flash_area_close(fa);
	if (rc) {
		return rc;
	}

	v1_raw->header_magic = sys_le32_to_cpu(v1_raw->header_magic);
	v1_raw->header_size = sys_le16_to_cpu(v1_raw->header_size);

	/*
	 * Larger values in header_size than BOOT_HEADER_SIZE_V1 are
	 * possible, e.g. if Zephyr was linked with
	 * CONFIG_ROM_START_OFFSET > BOOT_HEADER_SIZE_V1.
	 */
	if ((v1_raw->header_magic != BOOT_HEADER_MAGIC_V1) ||
	    (v1_raw->header_size < BOOT_HEADER_SIZE_V1)) {
		return -EIO;
	}

	v1_raw->image_load_address = sys_le32_to_cpu(v1_raw->image_load_address);
	v1_raw->image_size = sys_le32_to_cpu(v1_raw->image_size);
	v1_raw->image_flags = sys_le32_to_cpu(v1_raw->image_flags);
	v1_raw->version.revision = sys_le16_to_cpu(v1_raw->version.revision);
	v1_raw->version.build_num = sys_le32_to_cpu(v1_raw->version.build_num);

	return 0;
}

int boot_read_bank_header(uint8_t area_id, struct mcuboot_img_header *header, size_t header_size)
{
	int rc;
	struct mcuboot_v1_raw_header v1_raw;
	struct mcuboot_img_sem_ver *sem_ver;
	size_t v1_min_size = (sizeof(uint32_t) + sizeof(struct mcuboot_img_header_v1));

	/*
	 * Only version 1 image headers are supported.
	 */
	if (header_size < v1_min_size) {
		return -ENOMEM;
	}
	rc = boot_read_v1_header(area_id, &v1_raw);
	if (rc) {
		return rc;
	}

	header->mcuboot_version = 1U;
	header->h.v1.image_size = v1_raw.image_size;
	sem_ver = &header->h.v1.sem_ver;
	sem_ver->major = v1_raw.version.major;
	sem_ver->minor = v1_raw.version.minor;
	sem_ver->revision = v1_raw.version.revision;
	sem_ver->build_num = v1_raw.version.build_num;
	return 0;
}

int mcuboot_swap_type(void)
{
	return boot_swap_type();
}

bool boot_is_img_confirmed(void)
{
	struct boot_swap_state state;
	const struct flash_area *fa;
	int rc;

	rc = flash_area_open(ACTIVE_SLOT_FLASH_AREA_ID, &fa);
	if (rc) {
		return false;
	}

	rc = boot_read_swap_state(fa, &state);
	flash_area_close(fa);
	if (rc != 0) {
		return false;
	}

	if (state.magic == BOOT_MAGIC_UNSET) {
		/* This is initial/preprogramed image.
		 * Such image can neither be reverted nor physically confirmed.
		 * Treat this image as confirmed which ensures consistency
		 * with `boot_write_img_confirmed...()` procedures.
		 */
		return true;
	}

	return state.image_ok == BOOT_FLAG_SET;
}

int boot_erase_img_bank(uint8_t area_id)
{
	const struct flash_area *fa;
	int rc;

	rc = flash_area_open(area_id, &fa);
	if (rc) {
		return rc;
	}

	rc = flash_area_flatten(fa, 0, fa->fa_size);

	flash_area_close(fa);

	return rc;
}

ssize_t boot_get_trailer_status_offset(size_t area_size)
{
	return (ssize_t)area_size - BOOT_MAGIC_SZ - BOOT_MAX_ALIGN * 2;
}

ssize_t boot_get_area_trailer_status_offset(uint8_t area_id)
{
	int rc;
	const struct flash_area *fa;
	ssize_t offset;

	rc = flash_area_open(area_id, &fa);
	if (rc) {
		return rc;
	}

	offset = boot_get_trailer_status_offset(fa->fa_size);

	flash_area_close(fa);

	if (offset < 0) {
		return -EFAULT;
	}

	return offset;
}

/*
 * Containers for the boot ROM.
 */

/* Erase the flash page that holds the offset @p off of @p fa. */
static int erase_page_at(const struct flash_area *fa, size_t off)
{
	struct flash_pages_info page;
	int rc;

	rc = flash_get_page_info_by_offs(flash_area_get_device(fa), fa->fa_off + off, &page);
	if (rc != 0) {
		return rc;
	}

	return flash_area_flatten(fa, page.start_offset - fa->fa_off, page.size);
}

/* Compare the result of the format check of a container with the header of the image.
 * @p avail is the number of bytes of the payload in @p payload, @p total its size.
 */
static int classify(const struct image_header *hdr, const void *payload, size_t avail, size_t total)
{
	bool non_bootable = (hdr->ih_flags & IMAGE_F_NON_BOOTABLE) != 0U;
	int rc = nxp_boot_soc_check_container(payload, avail, total);

	if (!non_bootable) {
		if (rc == 0 || !IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT)) {
			LOG_ERR("Container is not marked non-bootable");
			return -EINVAL;
		}

		/* An application image, MCUboot installs it. */
		return -ENOTSUP;
	}

	if (rc == -EINVAL) {
		LOG_ERR("Image is not a container for the boot ROM");
	}

	return rc;
}

static int slot0_confirmed(void)
{
	if (IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT) && !boot_is_img_confirmed()) {
		LOG_ERR("Slot 0 is not confirmed, slot 1 holds its revert image");
		return -EBUSY;
	}

	return 0;
}

int nxp_boot_check_header(const void *data, size_t len, size_t size)
{
	struct image_header hdr;
	size_t avail;
	int rc;

	if (len < sizeof(hdr)) {
		return -EAGAIN;
	}

	/* The data comes from a transport buffer, which may not be aligned. */
	memcpy(&hdr, data, sizeof(hdr));

	if (hdr.ih_magic != IMAGE_MAGIC || size <= hdr.ih_hdr_size) {
		return -EINVAL;
	}

	avail = (len > hdr.ih_hdr_size) ? (len - hdr.ih_hdr_size) : 0U;
	rc = classify(&hdr, (const uint8_t *)data + hdr.ih_hdr_size, avail, size - hdr.ih_hdr_size);
	if (rc != 0 && rc != -EAGAIN) {
		return rc;
	}

	/* The result of -EAGAIN stands if slot 0 is confirmed. */
	return (slot0_confirmed() == 0) ? rc : -EBUSY;
}

/* Check slot 1. When it holds a container, return its address and size. */
static int slot_check(uint32_t *addr, uint32_t *size)
{
	const struct flash_area *fa;
	struct image_header hdr;
	uint8_t peek[NXP_BOOT_PEEK_MAX];
	size_t start;
	size_t peek_len;
	int rc;

	rc = flash_area_open(SLOT1_ID, &fa);
	if (rc != 0) {
		return rc;
	}

	start = boot_get_image_start_offset(SLOT1_ID);

	rc = flash_area_read(fa, start, &hdr, sizeof(hdr));
	if (rc != 0) {
		goto out;
	}

	if (hdr.ih_magic != IMAGE_MAGIC) {
		rc = -EINVAL;
		goto out;
	}

	if (hdr.ih_img_size == 0U ||
	    ((uint64_t)start + hdr.ih_hdr_size + hdr.ih_img_size) >
		    (uint64_t)boot_get_trailer_status_offset(fa->fa_size)) {
		rc = -EFBIG;
		goto out;
	}

	peek_len = MIN(hdr.ih_img_size, sizeof(peek));
	rc = flash_area_read(fa, start + hdr.ih_hdr_size, peek, peek_len);
	if (rc != 0) {
		goto out;
	}

	rc = classify(&hdr, peek, peek_len, hdr.ih_img_size);
	if (rc == -EAGAIN) {
		/* Slot 1 holds a whole image, so a short container cannot be valid. */
		rc = -EINVAL;
	}

	if (rc == 0) {
		rc = slot0_confirmed();
	}

	if (rc == 0) {
		*addr = (uint32_t)(fa->fa_off + start + hdr.ih_hdr_size);
		*size = hdr.ih_img_size;
	}
out:
	flash_area_close(fa);

	return rc;
}

int nxp_boot_check_slot(void)
{
	uint32_t addr;
	uint32_t size;

	return slot_check(&addr, &size);
}

void nxp_boot_cancel(void)
{
	nxp_boot_soc_cancel();
}

/* Erase the header and the trailer of slot 1 when it holds a container, so that each container
 * is offered to the boot ROM once. An application image is left to MCUboot.
 */
static void slot_clear(void)
{
	const struct flash_area *fa;
	struct image_header hdr;
	size_t start;

	if (flash_area_open(SLOT1_ID, &fa) != 0) {
		return;
	}

	start = boot_get_image_start_offset(SLOT1_ID);

	if (flash_area_read(fa, start, &hdr, sizeof(hdr)) == 0 && hdr.ih_magic == IMAGE_MAGIC &&
	    (hdr.ih_flags & IMAGE_F_NON_BOOTABLE) != 0U &&
	    (erase_page_at(fa, start) != 0 ||
	     erase_page_at(fa, boot_get_trailer_status_offset(fa->fa_size)) != 0)) {
		LOG_ERR("Clearing slot 1 failed");
	}

	flash_area_close(fa);
}

/* Check slot 1 before it is selected. A container is also handed to the boot ROM after the
 * selection, which the caller does with nxp_boot_soc_arm().
 */
static int slot1_prepare(uint32_t *addr, uint32_t *size, bool *container)
{
	int rc = slot_check(addr, size);

	*container = (rc == 0);

	switch (rc) {
	case 0:
	case -ENOTSUP:
		/* A container, or an application image that MCUboot installs. */
		return 0;
	case -EINVAL:
		return -EBADMSG;
	default:
		return rc;
	}
}

int boot_set_next_slot(uint8_t area_id, bool active, bool confirm)
{
	const struct flash_area *fa;
	uint32_t addr = 0;
	uint32_t size = 0;
	bool container = false;
	int rc;

	if (!active && area_id == SLOT1_ID) {
		rc = slot1_prepare(&addr, &size, &container);
		if (rc != 0) {
			return rc;
		}
	}

	if (flash_area_open(area_id, &fa) != 0) {
		return -ENOENT;
	}

	rc = boot_set_next(fa, active, confirm);
	flash_area_close(fa);

	switch (rc) {
	case 0:
		break;
	case BOOT_EFLASH:
		return -EIO;
	case BOOT_EBADVECT:
		return -EFAULT;
	case BOOT_EBADIMAGE:
		return -EBADMSG;
	default:
		return -EINVAL;
	}

	if (container) {
		rc = nxp_boot_soc_arm(addr, size);
		if (rc != 0) {
			LOG_ERR("Writing the boot ROM request failed: %d", rc);
		}

		return rc;
	}

	return 0;
}

int boot_write_img_confirmed(void)
{
	if (boot_set_next_slot(ACTIVE_SLOT_FLASH_AREA_ID, true, true) != 0) {
		return -EIO;
	}

	return 0;
}

int boot_write_img_confirmed_multi(int image_index)
{
	int rc;

	rc = boot_set_confirmed_multi(image_index);
	if (rc) {
		return -EIO;
	}

	return 0;
}

int boot_request_upgrade_multi(int image_index, int permanent)
{
	uint32_t addr = 0;
	uint32_t size = 0;
	bool container = false;
	int rc;

	if (image_index == IMAGE_INDEX_0) {
		rc = slot1_prepare(&addr, &size, &container);
		if (rc != 0) {
			return rc;
		}
	}

	rc = boot_set_pending_multi(image_index, permanent);
	if (rc) {
		return -EFAULT;
	}

	if (container) {
		return nxp_boot_soc_arm(addr, size);
	}

	return 0;
}

int boot_request_upgrade(int permanent)
{
	return boot_request_upgrade_multi(IMAGE_INDEX_0, permanent);
}

#if defined(CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR)
static int upload_check(const struct img_mgmt_upload_req *req)
{
	if (req->off != 0U) {
		return 0;
	}

	switch (nxp_boot_check_header(req->img_data.value, req->img_data.len, req->size)) {
	case 0:
	case -EAGAIN:
	case -ENOTSUP:
		/* A container, one that the first chunk is too short to tell, or an application
		 * image that MCUboot installs.
		 */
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
		nxp_boot_cancel();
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
#endif /* CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR */

/* Report the result of the boot ROM, and make the update a one-shot. */
static int nxp_boot_init(void)
{
	enum nxp_boot_soc_status status;
	uint32_t addr;
	uint32_t size;
	int swap_type;

#if defined(CONFIG_NXP_BOOT_IMG_MANAGER_MCUMGR)
	mgmt_callback_register(&img_callback);
#endif

	status = nxp_boot_soc_get_status();
	if (status == NXP_BOOT_SOC_DONE) {
		slot_clear();

		return 0;
	}

	if (status == NXP_BOOT_SOC_PENDING) {
		return 0;
	}

	/* Without MCUboot, slot 1 was selected but the request was not written, or the device
	 * was reset before it could be. Write it now and reset so that the boot ROM runs it.
	 * MCUboot clears the trailer of a non-bootable slot 1 before the application runs, so
	 * this does not apply.
	 */
	if (IS_ENABLED(CONFIG_BOOTLOADER_MCUBOOT)) {
		return 0;
	}

	swap_type = mcuboot_swap_type_multi(IMAGE_INDEX_0);
	if ((swap_type == BOOT_SWAP_TYPE_TEST || swap_type == BOOT_SWAP_TYPE_PERM) &&
	    slot_check(&addr, &size) == 0 && nxp_boot_soc_arm(addr, size) == 0) {
		sys_reboot(SYS_REBOOT_WARM);
	}

	return 0;
}

SYS_INIT(nxp_boot_init, POST_KERNEL, 999);
