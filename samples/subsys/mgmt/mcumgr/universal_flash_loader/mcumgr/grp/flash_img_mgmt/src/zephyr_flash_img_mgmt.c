/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/net_buf.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/minmax.h>

#include <zephyr/mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt.h>
#include <mgmt/mcumgr/grp/flash_img_mgmt/flash_img_mgmt_priv.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mcumgr_flash_img_grp, CONFIG_MCUMGR_GRP_FLASH_IMG_LOG_LEVEL);

#ifdef CONFIG_MCUMGR_GRP_FLASH_IMG_MUTEX
K_MUTEX_DEFINE(flash_img_mgmt_mutex);
#endif

#define FLASH_IMG_SLOT_ENTRY(node_id)								\
	[DT_PARTITION_ID(node_id)] =  {								\
		.labels = COND_CODE_0(DT_NUM_NODELABELS(node_id), (NULL),			\
				((const char *const[])DT_NODELABEL_STRING_ARRAY(node_id))),	\
		.fa = PARTITION_BY_NODE(node_id),						\
		IF_DISABLED(CONFIG_MCUMGR_GRP_FLASH_IMG_IGNORE_READ_ONLY,			\
			    (.read_only = DT_PROP_OR(node_id, read_only, false),))		\
	},

#define FLASH_IMG_SLOT_ENTRY_FIXED_PARTITION(node_id)						\
	DT_FOREACH_CHILD_STATUS_OKAY(node_id, FLASH_IMG_SLOT_ENTRY)

const struct flash_img_mgmt_entry flash_img_mgmt_entries[] = {
	DT_FOREACH_STATUS_OKAY(zephyr_mapped_partition, FLASH_IMG_SLOT_ENTRY)
	DT_FOREACH_STATUS_OKAY(fixed_partitions, FLASH_IMG_SLOT_ENTRY_FIXED_PARTITION)
};

const size_t flash_img_mgmt_entry_cnt = ARRAY_SIZE(flash_img_mgmt_entries);

/* Data buffer for read and verify operations, should only be used in the single SMP context */
uint8_t flash_img_mgmt_data_buffer[CONFIG_MCUMGR_TRANSPORT_NETBUF_SIZE] __net_buf_align;

void flash_img_mgmt_take_lock(void)
{
#ifdef CONFIG_MCUMGR_GRP_FLASH_IMG_MUTEX
	k_mutex_lock(&flash_img_mgmt_mutex, K_FOREVER);
#endif
}

void flash_img_mgmt_release_lock(void)
{
#ifdef CONFIG_MCUMGR_GRP_FLASH_IMG_MUTEX
	k_mutex_unlock(&flash_img_mgmt_mutex);
#endif
}

static bool flash_img_mgmt_is_read_only(uint8_t id)
{
#ifndef CONFIG_MCUMGR_GRP_FLASH_IMG_IGNORE_READ_ONLY
	if (id >= flash_img_mgmt_entry_cnt) {
		return false;
	}
	return flash_img_mgmt_entries[id].read_only;
#else
	return false;
#endif
}

static int flash_img_mgmt_flash_check_needs_erase(const struct flash_area *fa, off_t offset,
						  size_t num_bytes, bool *needs_erase)
{
	uint32_t data[16];
	off_t addr = max(0, ROUND_DOWN(offset, 4U));
	off_t end = min(ROUND_UP(offset + num_bytes, 4U), fa->fa_size);
	int bytes_to_read;
	int rc;
	int i;
	uint32_t erased_val_32;

	erased_val_32 = ERASED_VAL_32(flash_area_erased_val(fa));

	for (; addr < end; addr += sizeof(data)) {
		if ((size_t)(end - addr) < sizeof(data)) {
			bytes_to_read = end - addr;
		} else {
			bytes_to_read = sizeof(data);
		}

		rc = flash_area_read(fa, addr, data, bytes_to_read);
		if (rc < 0) {
			LOG_ERR("Failed to read data from flash area: %d", rc);
			return FLASH_IMG_MGMT_ERR_FLASH_READ_FAILED;
		}

		for (i = 0; i < bytes_to_read / 4; i++) {
			if (data[i] != erased_val_32) {
				*needs_erase = true;
				return 0;
			}
		}
	}

	*needs_erase = false;
	return 0;
}

int flash_img_mgmt_erase_slot(uint8_t slot)
{
	const struct flash_area *fa;
	int rc;
	bool needs_erase;

	if (flash_img_mgmt_is_read_only(slot)) {
		return FLASH_IMG_MGMT_ERR_READ_ONLY_PARTITION;
	}

	rc = flash_area_open(slot, &fa);

	if (rc != 0) {
		LOG_ERR("Failed to open flash area ID %d: %d", slot, rc);
		return FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED;
	}

	rc = flash_img_mgmt_flash_check_needs_erase(fa, 0, fa->fa_size, &needs_erase);
	if (rc != 0) {
		flash_area_close(fa);
		return rc;
	}

	if (needs_erase) {
		rc = flash_area_flatten(fa, 0, fa->fa_size);

		if (rc != 0) {
			LOG_ERR("Failed to erase flash area: %d", rc);
			rc = FLASH_IMG_MGMT_ERR_FLASH_ERASE_FAILED;
		}
	}

	flash_area_close(fa);

	return rc;
}

int flash_img_mgmt_read_data(uint8_t id, off_t offset, void *dst, size_t num_bytes)
{
	const struct flash_area *fa;
	int rc;

	rc = flash_area_open(id, &fa);
	if (rc != 0) {
		LOG_ERR("Failed to open flash area ID %u: %d", id, rc);
		return FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED;
	}

	rc = flash_area_read(fa, offset, dst, num_bytes);
	flash_area_close(fa);

	if (rc != 0) {
		LOG_ERR("Failed to read data from flash: %d", rc);
		return FLASH_IMG_MGMT_ERR_FLASH_READ_FAILED;
	}

	return FLASH_IMG_MGMT_ERR_OK;
}

static int flash_img_mgmt_verify_data(const struct flash_area *fa, off_t offset,
				      const void *data, size_t num_bytes)
{
	int rc;

	ZASSERT_NORMAL(num_bytes <= sizeof(flash_img_mgmt_data_buffer));

	rc = flash_area_read(fa, offset, flash_img_mgmt_data_buffer, num_bytes);
	if (rc < 0) {
		LOG_ERR("Failed to read data for verification: %d", rc);
		return FLASH_IMG_MGMT_ERR_FLASH_READ_FAILED;
	}

	if (memcmp(data, flash_img_mgmt_data_buffer, num_bytes) != 0) {
		return FLASH_IMG_MGMT_ERR_MISMATCH;
	}

	return FLASH_IMG_MGMT_ERR_OK;
}

int flash_img_mgmt_get_align(uint8_t id, uint32_t *align)
{
	const struct flash_area *fa;
	int rc;

	rc = flash_area_open(id, &fa);
	if (rc != 0) {
		LOG_ERR("Failed to open flash area ID %u: %d", id, rc);
		return FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED;
	}

	*align = flash_area_align(fa);

	flash_area_close(fa);

	return 0;
}

int flash_img_mgmt_write_data(uint8_t id, off_t offset, const void *data, size_t num_bytes)
{
	const struct flash_area *fa;
	size_t align, tail, body;
	int rc;

	if (flash_img_mgmt_is_read_only(id)) {
		return FLASH_IMG_MGMT_ERR_READ_ONLY_PARTITION;
	}

	rc = flash_area_open(id, &fa);
	if (rc != 0) {
		LOG_ERR("Failed to open flash area ID %u: %d", id, rc);
		return FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED;
	}

	align = flash_area_align(fa);
	tail = num_bytes % align;
	body = num_bytes - tail;

	if (align > sizeof(flash_img_mgmt_data_buffer)) {
		LOG_ERR("Write block too large: %zu", align);
		flash_area_close(fa);
		return FLASH_IMG_MGMT_ERR_FLASH_WRITE_FAILED;
	}

	if (body != 0U) {
		rc = flash_area_write(fa, offset, data, body);
	}

	/* Only the last chunk may be unaligned, pad it to a full write block */
	if (rc == 0 && tail != 0U) {
		memset(flash_img_mgmt_data_buffer, flash_area_erased_val(fa), align);
		memcpy(flash_img_mgmt_data_buffer, (const uint8_t *)data + body, tail);
		rc = flash_area_write(fa, offset + body, flash_img_mgmt_data_buffer, align);
	}

	if (rc != 0) {
		LOG_ERR("Failed to write data to flash: %d", rc);
		flash_area_close(fa);
		return FLASH_IMG_MGMT_ERR_FLASH_WRITE_FAILED;
	}

#ifdef CONFIG_MCUMGR_GRP_FLASH_IMG_CHECK
	rc = flash_img_mgmt_verify_data(fa, offset, data, num_bytes);
#endif

	flash_area_close(fa);

	return rc;
}

int flash_img_mgmt_get_erase_pages(const struct device *dev,
				   off_t *start, off_t *end,
				   off_t offset, size_t num_bytes)
{
	const struct flash_parameters *fp = flash_get_parameters(dev);
	int rc;
	struct flash_pages_info page;
	off_t page_offset_end;

	if ((flash_params_get_erase_cap(fp) & FLASH_ERASE_C_EXPLICIT) == 0) {
		*end = offset + num_bytes;
		*start = offset;
		return 0;
	}

	if (num_bytes == 0) {
		return -EINVAL;
	}

	page_offset_end = offset + num_bytes - 1U;
	rc = flash_get_page_info_by_offs(dev, page_offset_end, &page);
	if (rc != 0) {
		return rc;
	}
	*end = page.start_offset + page.size;

	rc = flash_get_page_info_by_offs(dev, offset, &page);
	if (rc != 0) {
		return rc;
	}
	*start = page.start_offset;

	return rc;
}

int flash_img_mgmt_erase_data(uint8_t id, off_t offset, size_t num_bytes)
{
	const struct device *dev;
	const struct flash_area *fa;
	int rc;
	off_t page_offset_start, page_offset_end;
	bool needs_erase;

	if (flash_img_mgmt_is_read_only(id)) {
		return FLASH_IMG_MGMT_ERR_READ_ONLY_PARTITION;
	}

	rc = flash_area_open(id, &fa);
	if (rc != 0) {
		LOG_ERR("Failed to open flash area ID %u: %d", id, rc);
		return FLASH_IMG_MGMT_ERR_FLASH_OPEN_FAILED;
	}

	rc = flash_img_mgmt_flash_check_needs_erase(fa, offset, num_bytes, &needs_erase);
	if (rc != 0) {
		flash_area_close(fa);
		return rc;
	}

	if (!needs_erase) {
		flash_area_close(fa);
		return FLASH_IMG_MGMT_ERR_OK;
	}

	/* Align requested erase size to the erase-block-size */
	dev = flash_area_get_device(fa);
	if (dev == NULL) {
		flash_area_close(fa);
		return FLASH_IMG_MGMT_ERR_FLASH_AREA_DEVICE_NULL;
	}

	rc = flash_img_mgmt_get_erase_pages(dev, &page_offset_start, &page_offset_end,
					    offset + fa->fa_off, num_bytes);

	if (rc != 0) {
		flash_area_close(fa);
		return FLASH_IMG_MGMT_ERR_INVALID_PAGE_OFFSET;
	}

	page_offset_start -= fa->fa_off;
	page_offset_end -= fa->fa_off;

	rc = flash_area_flatten(fa, page_offset_start, page_offset_end - page_offset_start);
	flash_area_close(fa);

	if (rc != 0) {
		LOG_ERR("Failed to erase data on flash: %d", rc);
		return FLASH_IMG_MGMT_ERR_FLASH_ERASE_FAILED;
	}

	return FLASH_IMG_MGMT_ERR_OK;
}
