/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/disk/scsi_disk.h>
#include <zephyr/drivers/disk/scsi_disk_volume.h>
#include <zephyr/sys/util.h>

struct scsi_disk_volume_slot {
	bool active;
	struct scsi_device *sdev;
	struct scsi_disk disk;
	char disk_name[16];
};

static struct scsi_disk_volume_slot scsi_disk_volumes[CONFIG_SCSI_DISK_VOLUME_SLOTS];

static struct scsi_disk_volume_slot *scsi_disk_volume_find_sdev(const struct scsi_device *sdev)
{
	if (sdev == NULL) {
		return NULL;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(scsi_disk_volumes); i++) {
		struct scsi_disk_volume_slot *slot = &scsi_disk_volumes[i];

		if (slot->active && slot->sdev == sdev) {
			return slot;
		}
	}

	return NULL;
}

static struct scsi_disk_volume_slot *scsi_disk_volume_alloc(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(scsi_disk_volumes); i++) {
		struct scsi_disk_volume_slot *slot = &scsi_disk_volumes[i];

		if (!slot->active) {
			return slot;
		}
	}

	return NULL;
}

int scsi_disk_volume_register(struct scsi_device *sdev, const char *disk_name)
{
	struct scsi_disk_volume_slot *slot;
	int ret;

	if (sdev == NULL || disk_name == NULL) {
		return -EINVAL;
	}

	if (scsi_disk_volume_find_sdev(sdev) != NULL) {
		return -EALREADY;
	}

	slot = scsi_disk_volume_alloc();
	if (slot == NULL) {
		return -ENOMEM;
	}

	slot->disk.lba_offset = 0U;
	slot->disk.sector_count = 0U;

	ret = scsi_disk_register(&slot->disk, sdev, disk_name);
	if (ret != 0) {
		return ret;
	}

	(void)strncpy(slot->disk_name, disk_name, sizeof(slot->disk_name) - 1U);
	slot->disk_name[sizeof(slot->disk_name) - 1U] = '\0';
	slot->sdev = sdev;
	slot->active = true;

	return 0;
}

int scsi_disk_volume_unregister(struct scsi_device *sdev)
{
	struct scsi_disk_volume_slot *slot = scsi_disk_volume_find_sdev(sdev);
	int ret;

	if (slot == NULL) {
		return 0;
	}

	if (!slot->disk.registered) {
		slot->active = false;
		slot->sdev = NULL;
		slot->disk_name[0] = '\0';
		return 0;
	}

	ret = scsi_disk_unregister(&slot->disk);
	if (ret != 0) {
		return ret;
	}

	slot->active = false;
	slot->sdev = NULL;
	slot->disk_name[0] = '\0';
	return 0;
}

bool scsi_disk_volume_is_registered(const struct scsi_device *sdev)
{
	const struct scsi_disk_volume_slot *slot = scsi_disk_volume_find_sdev(sdev);

	return slot != NULL && slot->disk.registered;
}
