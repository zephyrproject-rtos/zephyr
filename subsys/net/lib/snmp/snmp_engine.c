/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The identity and timeliness of the SNMP engine: snmpEngineID,
 * snmpEngineBoots and snmpEngineTime of RFC 3411, maintained as RFC 3414
 * section 2.2 describes. The agent re-initializes the engine whenever it
 * starts.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_snmp, CONFIG_SNMP_LOG_LEVEL);

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "snmp_engine.h"
#include "snmp_storage.h"

/* An identifier in the variable length format of RFC 3411: the enterprise
 * number with the first bit set, a format octet and at most 27 octets of
 * data. Those the agent derives carry the device identifier as format 5,
 * octets that were administratively assigned.
 */
#define ID_FORMAT_FLAG   0x80000000U
#define ID_FORMAT_OCTETS 5U
#define ID_HEAD_LEN      5U
#define ID_DATA_MAX_LEN  (SNMP_ENGINE_ID_MAX_LEN - ID_HEAD_LEN)

/* Largest value of snmpEngineBoots and snmpEngineTime. */
#define ENGINE_MAX   INT32_MAX
/* How long snmpEngineTime runs before it restarts from zero. */
#define TIME_WRAP_MS (((int64_t)ENGINE_MAX + 1) * MSEC_PER_SEC)

/* RFC 5343: names the default context of the local engine, never an engine. */
static const uint8_t local_engine_id[] = {0x80, 0x00, 0x00, 0x00, 0x06};

static K_MUTEX_DEFINE(engine_lock);

/* The identifier the application set, used at the next start. */
static uint8_t app_id[SNMP_ENGINE_ID_MAX_LEN];
static size_t app_id_len;

/* The engine as last started; boots is zero before the first start. */
static uint8_t engine_id[SNMP_ENGINE_ID_MAX_LEN];
static size_t engine_id_len;
static int32_t engine_boots;
/* Kernel uptime at which snmpEngineBoots last changed. */
static int64_t boots_epoch_ms;

static bool all_octets(const uint8_t *data, size_t len, uint8_t octet)
{
	for (size_t i = 0; i < len; i++) {
		if (data[i] != octet) {
			return false;
		}
	}

	return true;
}

bool snmp_engine_id_valid(const uint8_t *id, size_t len)
{
	if (id == NULL || len < SNMP_ENGINE_ID_MIN_LEN || len > SNMP_ENGINE_ID_MAX_LEN) {
		return false;
	}

	/* RFC 3411: neither all zeros nor all 0xff */
	if (all_octets(id, len, 0x00U) || all_octets(id, len, 0xffU)) {
		return false;
	}

	return len != sizeof(local_engine_id) || memcmp(id, local_engine_id, len) != 0;
}

void snmp_engine_set_id(const uint8_t *id, size_t len)
{
	k_mutex_lock(&engine_lock, K_FOREVER);

	if (id == NULL) {
		app_id_len = 0U;
	} else {
		memcpy(app_id, id, len);
		app_id_len = len;
	}

	k_mutex_unlock(&engine_lock);
}

/* Derive the identifier from the enterprise number of the build and the
 * device identifier. Returns its length, or -ENODATA.
 */
static int derive_id(uint8_t *id)
{
	ssize_t len;

	if (CONFIG_SNMP_ENTERPRISE_NUMBER == 0) {
		LOG_ERR("No engine ID and no enterprise number");

		return -ENODATA;
	}

	if (!IS_ENABLED(CONFIG_HWINFO)) {
		LOG_ERR("No engine ID and no hwinfo");

		return -ENODATA;
	}

	sys_put_be32(ID_FORMAT_FLAG | (uint32_t)CONFIG_SNMP_ENTERPRISE_NUMBER, id);
	id[4] = ID_FORMAT_OCTETS;

	len = hwinfo_get_device_id(&id[ID_HEAD_LEN], ID_DATA_MAX_LEN);
	if (len <= 0) {
		LOG_ERR("No device ID (%d)", (int)len);

		return -ENODATA;
	}

	/* Unprogrammed identification memory reads as all zeros or all ones */
	if (all_octets(&id[ID_HEAD_LEN], (size_t)len, 0x00U) ||
	    all_octets(&id[ID_HEAD_LEN], (size_t)len, 0xffU)) {
		LOG_ERR("Blank device ID");

		return -ENODATA;
	}

	return (int)ID_HEAD_LEN + (int)len;
}

/* The boots value of this start: one more than the stored one, which is the
 * first start when nothing is stored, and never beyond the maximum.
 */
static int next_boots(int32_t *boots)
{
	uint8_t buf[sizeof(uint32_t)];
	uint32_t stored;
	int ret;

	ret = snmp_storage_load(SNMP_STORAGE_ENGINE_BOOTS, buf, sizeof(buf));
	if (ret == -ENOENT) {
		*boots = 1;

		return 0;
	}

	if (ret != (int)sizeof(buf)) {
		LOG_ERR("snmpEngineBoots cannot be loaded (%d)", ret);

		return -EIO;
	}

	stored = sys_get_be32(buf);
	if (stored < 1U || stored > (uint32_t)ENGINE_MAX) {
		LOG_ERR("Stored snmpEngineBoots %u is out of range", (unsigned int)stored);

		return -EIO;
	}

	*boots = (stored == (uint32_t)ENGINE_MAX) ? ENGINE_MAX : (int32_t)stored + 1;

	return 0;
}

static int store_boots(int32_t boots)
{
	uint8_t buf[sizeof(uint32_t)];
	int ret;

	sys_put_be32((uint32_t)boots, buf);

	ret = snmp_storage_store(SNMP_STORAGE_ENGINE_BOOTS, buf, sizeof(buf));
	if (ret != 0) {
		LOG_ERR("snmpEngineBoots cannot be stored (%d)", ret);

		return -EIO;
	}

	return 0;
}

int snmp_engine_start(void)
{
	uint8_t id[SNMP_ENGINE_ID_MAX_LEN];
	size_t id_len;
	int32_t boots;
	int ret = 0;

	k_mutex_lock(&engine_lock, K_FOREVER);

	if (app_id_len > 0U) {
		memcpy(id, app_id, app_id_len);
		id_len = app_id_len;
	} else {
		ret = derive_id(id);
		if (ret < 0) {
			goto out;
		}

		id_len = (size_t)ret;
	}

	/* RFC 3414: retrieve, increment and store the boots. An engine that
	 * cannot determine its latest boots value latches them at the maximum.
	 * The stored value stays, so the next start continues from it.
	 */
	ret = next_boots(&boots);
	if (ret == 0) {
		ret = store_boots(boots);
	}

	if (ret < 0) {
		LOG_WRN("snmpEngineBoots latched at its maximum");
		boots = ENGINE_MAX;
		ret = 0;
	}

	memcpy(engine_id, id, id_len);
	engine_id_len = id_len;
	engine_boots = boots;
	boots_epoch_ms = k_uptime_get();

out:
	k_mutex_unlock(&engine_lock);

	return ret;
}

int snmp_engine_get_id(uint8_t *buf)
{
	int ret;

	k_mutex_lock(&engine_lock, K_FOREVER);

	if (engine_boots == 0) {
		ret = -ENOENT;
	} else {
		memcpy(buf, engine_id, engine_id_len);
		ret = (int)engine_id_len;
	}

	k_mutex_unlock(&engine_lock);

	return ret;
}

int snmp_engine_clock(int64_t now_ms, int32_t *boots, int32_t *secs)
{
	int64_t elapsed;
	int ret = 0;

	k_mutex_lock(&engine_lock, K_FOREVER);

	if (engine_boots == 0) {
		ret = -ENOENT;
		goto out;
	}

	elapsed = (now_ms - boots_epoch_ms) / MSEC_PER_SEC;

	/* RFC 3411: when snmpEngineTime would exceed its maximum, the boots
	 * advance as on a re-initialization and the time restarts from zero.
	 */
	while (elapsed > ENGINE_MAX) {
		boots_epoch_ms += TIME_WRAP_MS;
		elapsed -= (int64_t)ENGINE_MAX + 1;

		if (engine_boots < ENGINE_MAX) {
			engine_boots++;

			/* RFC 3414: an engine that cannot tell its latest boots
			 * value latches at the maximum.
			 */
			if (store_boots(engine_boots) != 0) {
				LOG_WRN("snmpEngineBoots latched at its maximum");
				engine_boots = ENGINE_MAX;
			}
		}
	}

	*boots = engine_boots;
	*secs = (int32_t)MAX(elapsed, 0);

out:
	k_mutex_unlock(&engine_lock);

	return ret;
}
