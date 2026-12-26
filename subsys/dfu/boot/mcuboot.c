/*
 * Copyright (c) 2017 Nordic Semiconductor ASA
 * Copyright (c) 2016-2017 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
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

#include <bootutil/bootutil_public.h>
#include <zephyr/dfu/mcuboot.h>

#if defined(CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO)
#include <bootutil/boot_status.h>
#include <zephyr/retention/blinfo.h>
#endif

#include "mcuboot_priv.h"

/*
 * SLOT0/1_PARTITION use the TF-M-aware SLOT0/1_LABEL from mcuboot_priv.h so
 * that on TF-M non-secure builds the slot lookup table resolves to
 * slot0_ns_partition/slot1_ns_partition.
 */
#define SLOT0_PARTITION		SLOT0_LABEL
#define SLOT1_PARTITION		SLOT1_LABEL
#define SLOT2_PARTITION		slot2_partition
#define SLOT3_PARTITION		slot3_partition
#define SLOT4_PARTITION		slot4_partition
#define SLOT5_PARTITION		slot5_partition
#define SLOT6_PARTITION		slot6_partition
#define SLOT7_PARTITION		slot7_partition
#define SLOT8_PARTITION		slot8_partition
#define SLOT9_PARTITION		slot9_partition
#define SLOT10_PARTITION	slot10_partition
#define SLOT11_PARTITION	slot11_partition
#define SLOT12_PARTITION	slot12_partition
#define SLOT13_PARTITION	slot13_partition
#define SLOT14_PARTITION	slot14_partition
#define SLOT15_PARTITION	slot15_partition

LOG_MODULE_REGISTER(mcuboot_dfu, CONFIG_IMG_MANAGER_LOG_LEVEL);

/*
 * Helpers for image headers and trailers, as defined by mcuboot.
 */

/*
 * Strict defines: the definitions in the following block contain
 * values which are MCUboot implementation requirements.
 */

/* Header: */
#define BOOT_HEADER_MAGIC_V1 0x96f3b83d
#define BOOT_HEADER_SIZE_V1 32

enum IMAGE_INDEXES {
	IMAGE_INDEX_INVALID = -1,
	IMAGE_INDEX_0,
	IMAGE_INDEX_1,
	IMAGE_INDEX_2,
	IMAGE_INDEX_3,
	IMAGE_INDEX_4,
	IMAGE_INDEX_5,
	IMAGE_INDEX_6,
	IMAGE_INDEX_7,
};

#if defined(CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO)
#define ACTIVE_SLOT_FLASH_AREA_ID boot_fetch_active_slot_area_id()
#else
/* Get active partition. zephyr,code-partition chosen node must be defined */
#define ACTIVE_SLOT_FLASH_AREA_ID DT_PARTITION_ID(DT_CHOSEN(zephyr_code_partition))
#endif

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

/*
 * End of strict defines
 */

#if defined(CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO)
uint8_t boot_fetch_active_slot_number(void)
{
	int rc;
	uint8_t slot;

	rc = blinfo_lookup(BLINFO_RUNNING_SLOT, &slot, sizeof(slot));

	if (rc <= 0) {
		LOG_ERR("Failed to fetch active slot: %d", rc);

		return BOOT_INVALID_SLOT_ID;
	}

	return slot;
}

uint8_t boot_fetch_active_slot_area_id(void)
{
	uint8_t slot;

	slot = boot_fetch_active_slot_number();

	LOG_DBG("Active slot: %d", slot);
	/* Map slot number back to flash area ID */
	switch (slot) {
	case 0:
		return PARTITION_ID(SLOT0_PARTITION);

#if PARTITION_EXISTS(SLOT1_PARTITION)
	case 1:
		return PARTITION_ID(SLOT1_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT2_PARTITION)
	case 2:
		return PARTITION_ID(SLOT2_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT3_PARTITION)
	case 3:
		return PARTITION_ID(SLOT3_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT4_PARTITION)
	case 4:
		return PARTITION_ID(SLOT4_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT5_PARTITION)
	case 5:
		return PARTITION_ID(SLOT5_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT6_PARTITION)
	case 6:
		return PARTITION_ID(SLOT6_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT7_PARTITION)
	case 7:
		return PARTITION_ID(SLOT7_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT8_PARTITION)
	case 8:
		return PARTITION_ID(SLOT8_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT9_PARTITION)
	case 9:
		return PARTITION_ID(SLOT9_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT10_PARTITION)
	case 10:
		return PARTITION_ID(SLOT10_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT11_PARTITION)
	case 11:
		return PARTITION_ID(SLOT11_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT12_PARTITION)
	case 12:
		return PARTITION_ID(SLOT12_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT13_PARTITION)
	case 13:
		return PARTITION_ID(SLOT13_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT14_PARTITION)
	case 14:
		return PARTITION_ID(SLOT14_PARTITION);
#endif

#if PARTITION_EXISTS(SLOT15_PARTITION)
	case 15:
		return PARTITION_ID(SLOT15_PARTITION);
#endif

	default:
		break;
	}

	return BOOT_INVALID_SLOT_ID;
}
#else /* !CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO */

/* RAM_LOAD modes require runtime active-slot detection via blinfo.
 * If this assertion fires, make sure CONFIG_RETENTION_BOOTLOADER_INFO_TYPE_MCUBOOT
 * is enabled so that CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO can be selected.
 */
BUILD_ASSERT(!IS_ENABLED(CONFIG_MCUBOOT_BOOTLOADER_MODE_RAM_LOAD) &&
	     !IS_ENABLED(CONFIG_MCUBOOT_BOOTLOADER_MODE_RAM_LOAD_WITH_REVERT),
	     "RAM_LOAD bootloader mode requires CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO");

uint8_t boot_fetch_active_slot_area_id(void)
{
	return ACTIVE_SLOT_FLASH_AREA_ID;
}

uint8_t boot_fetch_active_slot_number(void)
{
	/* helper macro to build the following lookup table */
#define Z_SLOT_AREA_ID_ENTRY(n, _) \
	COND_CODE_1(PARTITION_EXISTS(SLOT##n##_PARTITION), \
		    ({PARTITION_ID(SLOT##n##_PARTITION), (n)},), ())

	/* Reverse-map the active flash area ID back to a MCUboot slot index. */
	static const uint8_t slot_area_ids[][2] = {
		LISTIFY(16, Z_SLOT_AREA_ID_ENTRY, ())
	};

#undef Z_SLOT_AREA_ID_ENTRY

	uint8_t area_id = ACTIVE_SLOT_FLASH_AREA_ID;

	for (uint8_t i = 0; i < ARRAY_SIZE(slot_area_ids); i++) {
		if (slot_area_ids[i][0] == area_id) {
			return slot_area_ids[i][1];
		}
	}

	LOG_ERR("Active slot area id %u does not match any known slot partition",
		area_id);

	return BOOT_INVALID_SLOT_ID;
}
#endif /* CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO */

#if defined(CONFIG_MCUBOOT_BOOTUTIL_LIB_FOR_SWAP_USING_OFFSET)
size_t boot_get_image_start_offset(uint8_t area_id)
{
	size_t off = 0;
	int image = IMAGE_INDEX_INVALID;

#if defined(CONFIG_IMG_ALLOW_SWAP_USING_OFFSET_PRIMARY_UPLOAD)
	if (area_id == PARTITION_ID(slot0_partition) ||
#if PARTITION_EXISTS(slot2_partition)
	    area_id == PARTITION_ID(slot2_partition) ||
#endif
#if PARTITION_EXISTS(slot4_partition)
	    area_id == PARTITION_ID(slot4_partition) ||
#endif
#if PARTITION_EXISTS(slot6_partition)
	    area_id == PARTITION_ID(slot6_partition) ||
#endif
#if PARTITION_EXISTS(slot8_partition)
	    area_id == PARTITION_ID(slot8_partition) ||
#endif
#if PARTITION_EXISTS(slot10_partition)
	    area_id == PARTITION_ID(slot10_partition) ||
#endif
#if PARTITION_EXISTS(slot12_partition)
	    area_id == PARTITION_ID(slot12_partition) ||
#endif
#if PARTITION_EXISTS(slot14_partition)
	    area_id == PARTITION_ID(slot14_partition) ||
#endif
	    0) {
		goto done;
	}
#endif

	if (area_id == PARTITION_ID(slot1_partition)) {
		image = IMAGE_INDEX_0;
#if PARTITION_EXISTS(slot3_partition)
	} else if (area_id == PARTITION_ID(slot3_partition)) {
		image = IMAGE_INDEX_1;
#endif
#if PARTITION_EXISTS(slot5_partition)
	} else if (area_id == PARTITION_ID(slot5_partition)) {
		image = IMAGE_INDEX_2;
#endif
#if PARTITION_EXISTS(slot7_partition)
	} else if (area_id == PARTITION_ID(slot7_partition)) {
		image = IMAGE_INDEX_3;
#endif
#if PARTITION_EXISTS(slot9_partition)
	} else if (area_id == PARTITION_ID(slot9_partition)) {
		image = IMAGE_INDEX_4;
#endif
#if PARTITION_EXISTS(slot11_partition)
	} else if (area_id == PARTITION_ID(slot11_partition)) {
		image = IMAGE_INDEX_5;
#endif
#if PARTITION_EXISTS(slot13_partition)
	} else if (area_id == PARTITION_ID(slot13_partition)) {
		image = IMAGE_INDEX_6;
#endif
#if PARTITION_EXISTS(slot15_partition)
	} else if (area_id == PARTITION_ID(slot15_partition)) {
		image = IMAGE_INDEX_7;
#endif
	}

	if (image != IMAGE_INDEX_INVALID) {
		/* Need to check status from primary slot to get correct offset for secondary
		 * slot image header
		 */
		const struct flash_area *fa;
		int rc;

		rc = flash_area_open(area_id, &fa);
		if (rc) {
			LOG_ERR("Flash open area %u failed: %d", area_id, rc);
			goto done;
		}

		if (mcuboot_swap_type_multi(image) != BOOT_SWAP_TYPE_REVERT) {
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
	}

done:
	LOG_DBG("Start offset for area %u: 0x%x", area_id, off);
	return off;
}
#endif /* CONFIG_MCUBOOT_BOOTUTIL_LIB_FOR_SWAP_USING_OFFSET */

static int boot_read_v1_header(uint8_t area_id,
			       struct mcuboot_v1_raw_header *v1_raw)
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
	 * Validity checks.
	 *
	 * Larger values in header_size than BOOT_HEADER_SIZE_V1 are
	 * possible, e.g. if Zephyr was linked with
	 * CONFIG_ROM_START_OFFSET > BOOT_HEADER_SIZE_V1.
	 */
	if ((v1_raw->header_magic != BOOT_HEADER_MAGIC_V1) ||
	    (v1_raw->header_size < BOOT_HEADER_SIZE_V1)) {
		return -EIO;
	}

	v1_raw->image_load_address =
		sys_le32_to_cpu(v1_raw->image_load_address);
	v1_raw->header_size = sys_le16_to_cpu(v1_raw->header_size);
	v1_raw->image_size = sys_le32_to_cpu(v1_raw->image_size);
	v1_raw->image_flags = sys_le32_to_cpu(v1_raw->image_flags);
	v1_raw->version.revision =
		sys_le16_to_cpu(v1_raw->version.revision);
	v1_raw->version.build_num =
		sys_le32_to_cpu(v1_raw->version.build_num);

	return 0;
}

int boot_read_bank_header(uint8_t area_id,
			  struct mcuboot_img_header *header,
			  size_t header_size)
{
	int rc;
	struct mcuboot_v1_raw_header v1_raw;
	struct mcuboot_img_sem_ver *sem_ver;
	size_t v1_min_size = (sizeof(uint32_t) +
			      sizeof(struct mcuboot_img_header_v1));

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

	/*
	 * Copy just the fields we care about into the return parameter.
	 *
	 * - header_magic:       skip (only used to check format)
	 * - image_load_address: skip (only matters for PIC code)
	 * - header_size:        skip (only used to check format)
	 * - image_size:         include
	 * - image_flags:        skip (all unsupported or not relevant)
	 * - version:            include
	 */
	header->mcuboot_version = 1U;
	header->h.v1.image_size = v1_raw.image_size;
	sem_ver = &header->h.v1.sem_ver;
	sem_ver->major = v1_raw.version.major;
	sem_ver->minor = v1_raw.version.minor;
	sem_ver->revision = v1_raw.version.revision;
	sem_ver->build_num = v1_raw.version.build_num;
	return 0;
}

int mcuboot_swap_type_multi(int image_index)
{
	return boot_swap_type_multi(image_index);
}

int mcuboot_swap_type(void)
{
#ifdef FLASH_AREA_IMAGE_SECONDARY
	return boot_swap_type();
#else
	return BOOT_SWAP_TYPE_NONE;
#endif

}

int boot_request_upgrade(int permanent)
{
#ifdef FLASH_AREA_IMAGE_SECONDARY
	int rc;

	rc = boot_set_pending(permanent);
	if (rc) {
		return -EFAULT;
	}
#endif /* FLASH_AREA_IMAGE_SECONDARY */
	return 0;
}

int boot_request_upgrade_multi(int image_index, int permanent)
{
	int rc;

	rc = boot_set_pending_multi(image_index, permanent);
	if (rc) {
		return -EFAULT;
	}
	return 0;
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

int boot_write_img_confirmed(void)
{
	const struct flash_area *fa;
	int rc = 0;

	if (flash_area_open(ACTIVE_SLOT_FLASH_AREA_ID, &fa) != 0) {
		return -EIO;
	}

	if (boot_set_next(fa, true, true) != 0) {
		rc = -EIO;
	}

	flash_area_close(fa);

	return rc;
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
