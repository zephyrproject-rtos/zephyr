/*
 * Copyright (c) 2019 Laczen
 * Copyright (c) 2019 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __SETTINGS_NVS_H_
#define __SETTINGS_NVS_H_

#include <zephyr/kvss/nvs.h>
#include <zephyr/settings/settings.h>

#ifdef __cplusplus
extern "C" {
#endif

/* In the NVS backend, each setting is stored in two NVS entries:
 *	1. setting's name
 *	2. setting's value
 *
 * The NVS entry ID for the setting's value is determined implicitly based on
 * the ID of the NVS entry for the setting's name, once that is found. The
 * difference between name and value ID is constant and equal to
 * NVS_NAME_ID_OFFSET.
 *
 * Setting's name entries start from NVS_NAMECNT_ID + 1. The entry at
 * NVS_NAMECNT_ID is used to store the largest name ID in use.
 *
 * The range of name IDs is kept as small as possible: IDs are allocated
 * sequentially, and the ID of a deleted setting is reused before a new one
 * is allocated. Settings loading reads every ID up to the largest one in use,
 * so its time grows with that range, and when the range is full a new
 * setting is refused with -ENOMEM.
 *
 * Deleted records will not be found, only the last record will be
 * read.
 */
#define NVS_NAMECNT_ID 0x8000
#define NVS_NAME_ID_OFFSET 0x4000

struct settings_nvs {
	struct settings_store cf_store;
	struct nvs_fs cf_nvs;
	uint16_t last_name_id;
	const struct device *flash_dev;
#if CONFIG_SETTINGS_NVS_NAME_CACHE
	struct {
		uint16_t name_hash;
		uint16_t name_id;
	} cache[CONFIG_SETTINGS_NVS_NAME_CACHE_SIZE];

	uint16_t cache_next;
	uint16_t cache_total;
	bool loaded;
	/* Every name id from NVS_NAMECNT_ID + 1 to scan_from - 1 is in use. Ids from scan_from to
	 * last_name_id may include free ones. A value that is too low only costs reads; it must
	 * never be above a free id. Used only while loaded.
	 */
	uint16_t scan_from;
#endif
};

/* register nvs to be a source of settings */
int settings_nvs_src(struct settings_nvs *cf);

/* register nvs to be the destination of settings */
int settings_nvs_dst(struct settings_nvs *cf);

/* Initialize a nvs backend. */
int settings_nvs_backend_init(struct settings_nvs *cf);


#ifdef __cplusplus
}
#endif

#endif /* __SETTINGS_NVS_H_ */
