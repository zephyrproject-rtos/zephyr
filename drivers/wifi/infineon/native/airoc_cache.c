/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Scan cache: what scans found of recent networks, for WPA auto joins. It runs
 * on the driver thread.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "airoc.h"

static bool airoc_cache_is(const struct airoc_cache_entry *e, const uint8_t *ssid, size_t len)
{
	return e->ssid_len == len && memcmp(e->ssid, ssid, len) == 0;
}

static bool airoc_cache_has_bss(const struct airoc_cache_entry *e)
{
	for (size_t i = 0; i < AIROC_AUTO_SECS; i++) {
		if (e->found[i].count > 0U) {
			return true;
		}
	}

	return false;
}

/*
 * How much an entry is worth keeping: one from an earlier scan least, then
 * by its strongest access point.
 */
static int16_t airoc_cache_rank(const struct airoc_cache_entry *e, uint16_t sync_id)
{
	int16_t rank = INT16_MIN;

	if (e->sync_id == sync_id) {
		for (size_t i = 0; i < AIROC_AUTO_SECS; i++) {
			if (e->found[i].count > 0U) {
				rank = MAX(rank, e->found[i].rssi);
			}
		}
	}

	return rank;
}

/*
 * Count a scan result in the entry of its network. A network without one
 * takes the entry worth least, unless that is a stronger network of this scan.
 */
void airoc_cache_add(const struct device *dev, const struct wifi_scan_result *res)
{
	struct airoc_data *data = dev->data;
	uint16_t sync_id = data->scan.sync_id;
	struct airoc_cache_entry *e = &data->cache.entry[0];
	bool same;

	/* Networks a WPA auto join cannot use would only push others out. */
	if (res->ssid_length == 0U ||
	    (res->security != WIFI_SECURITY_TYPE_PSK &&
	     res->security != WIFI_SECURITY_TYPE_WPA_PSK &&
	     res->security != WIFI_SECURITY_TYPE_SAE &&
	     res->security != WIFI_SECURITY_TYPE_WPA_AUTO_PERSONAL)) {
		return;
	}
	ARRAY_FOR_EACH_PTR(data->cache.entry, c) {
		if (airoc_cache_is(c, res->ssid, res->ssid_length)) {
			e = c;
			break;
		}
		if (airoc_cache_rank(c, sync_id) < airoc_cache_rank(e, sync_id)) {
			e = c;
		}
	}
	same = airoc_cache_is(e, res->ssid, res->ssid_length);
	if (!same || e->sync_id != sync_id) {
		if (!same && airoc_cache_rank(e, sync_id) >= res->rssi) {
			return;
		}
		/* A new scan replaces what earlier ones found. */
		memset(e, 0, sizeof(*e));
		e->ssid_len = res->ssid_length;
		memcpy(e->ssid, res->ssid, res->ssid_length);
		e->sync_id = sync_id;
	}
	e->stamp = k_uptime_get_32();
	airoc_auto_count(e->found, res);
}

/* Fill in the scan results of the join from a recent entry for its network. */
bool airoc_cache_find(const struct device *dev)
{
	struct airoc_data *data = dev->data;
	struct airoc_join *join = &data->join;
	uint32_t now = k_uptime_get_32();

	data->cache.used = NULL;
	ARRAY_FOR_EACH_PTR(data->cache.entry, e) {
		if (airoc_cache_is(e, join->ssid, join->ssid_len) && e->stamp != 0U &&
		    now - e->stamp < CONFIG_WIFI_AIROC_HOST_SCAN_CACHE_TTL * MSEC_PER_SEC &&
		    airoc_cache_has_bss(e)) {
			memcpy(join->val.found, e->found, sizeof(e->found));
			data->cache.used = e;
			return true;
		}
	}

	return false;
}

/* The entry the join took led nowhere. */
void airoc_cache_drop(const struct device *dev)
{
	struct airoc_data *data = dev->data;

	if (data->cache.used != NULL) {
		memset(data->cache.used, 0, sizeof(*data->cache.used));
		data->cache.used = NULL;
	}
}
