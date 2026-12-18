/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Committed Security Floors, one PSA ITS entry per slot */

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <psa/internal_trusted_storage.h>
#include <zephyr/logging/log.h>
#include <zephyr/psa/its_ids.h>
#include <zephyr/sys/byteorder.h>

#include "auth_priv.h"
#include "../llext_priv.h"

LOG_MODULE_DECLARE(llext, CONFIG_LLEXT_LOG_LEVEL);

#define SLOTS CONFIG_LLEXT_AUTH_FLOOR_SLOTS
#define SLOT_UID(i)                                                                                \
	((psa_storage_uid_t)ZEPHYR_PSA_LLEXT_AUTH_ITS_UID_RANGE_BEGIN + (psa_storage_uid_t)(i))

BUILD_ASSERT(SLOTS <= ZEPHYR_PSA_LLEXT_AUTH_ITS_UID_RANGE_SIZE);

struct slot {
	struct llext_auth_identity id;
	uint32_t counter;
	bool used;
};

static struct slot slots[SLOTS];

/* Callers hold llext_lock. slots[] is only read once the load succeeded. */
static int load_cache(void)
{
	static bool cached;
	static bool corrupt;
	/* One spare byte, so that a longer entry reads as a length mismatch */
	uint8_t buf[LLEXT_AUTH_SLOT_LEN + 1U];

	if (cached) {
		return corrupt ? -EIO : 0;
	}

	memset(slots, 0, sizeof(slots));
	corrupt = false;

	for (unsigned int i = 0; i < SLOTS; i++) {
		size_t len = 0;
		psa_status_t status = psa_its_get(SLOT_UID(i), 0, sizeof(buf), buf, &len);

		if (status == PSA_ERROR_DOES_NOT_EXIST) {
			continue;
		}

		if (status != PSA_SUCCESS) {
			/* Left uncached, so the next lookup retries */
			LOG_ERR("Floor slot %u: read failed (%d)", i, status);
			return -EIO;
		}

		if (len != LLEXT_AUTH_SLOT_LEN || sys_get_le32(&buf[0]) != LLEXT_AUTH_SLOT_MAGIC) {
			LOG_ERR("Floor slot %u: corrupt", i);
			corrupt = true;
			continue;
		}

		memcpy(slots[i].id.vid, &buf[LLEXT_AUTH_SLOT_VID_OFF], sizeof(slots[i].id.vid));
		memcpy(slots[i].id.cid, &buf[LLEXT_AUTH_SLOT_CID_OFF], sizeof(slots[i].id.cid));
		slots[i].counter = sys_get_le32(&buf[LLEXT_AUTH_SLOT_CNT_OFF]);
		slots[i].used = true;

		for (unsigned int j = 0; j < i; j++) {
			if (slots[j].used && llext_auth_same_id(&slots[j].id, &slots[i].id)) {
				LOG_ERR("Floor slots %u and %u: same identity", j, i);
				corrupt = true;
			}
		}
	}

	cached = true;

	return corrupt ? -EIO : 0;
}

static struct slot *find_slot(const struct llext_auth_identity *id)
{
	for (unsigned int i = 0; i < SLOTS; i++) {
		if (slots[i].used && llext_auth_same_id(&slots[i].id, id)) {
			return &slots[i];
		}
	}

	return NULL;
}

int llext_auth_floor_committed(const struct llext_auth_identity *id, uint32_t *counter)
{
	const struct slot *s;
	int ret = load_cache();

	if (ret != 0) {
		return ret;
	}

	s = find_slot(id);
	*counter = s != NULL ? s->counter : 0U;

	return 0;
}

int llext_auth_floor_commit(const struct llext_auth_identity *id, uint32_t counter)
{
	uint8_t buf[LLEXT_AUTH_SLOT_LEN];
	struct slot *s;
	ptrdiff_t off;
	unsigned int idx;
	psa_status_t status;
	int ret = load_cache();

	if (ret != 0) {
		return ret;
	}

	s = find_slot(id);
	if (s != NULL && s->counter >= counter) {
		return 0;
	}

	if (s == NULL) {
		for (unsigned int i = 0; i < SLOTS && s == NULL; i++) {
			if (!slots[i].used) {
				s = &slots[i];
			}
		}

		if (s == NULL) {
			return -ENOSPC;
		}
	}

	sys_put_le32(LLEXT_AUTH_SLOT_MAGIC, &buf[0]);
	memcpy(&buf[LLEXT_AUTH_SLOT_VID_OFF], id->vid, sizeof(id->vid));
	memcpy(&buf[LLEXT_AUTH_SLOT_CID_OFF], id->cid, sizeof(id->cid));
	sys_put_le32(counter, &buf[LLEXT_AUTH_SLOT_CNT_OFF]);

	off = s - slots;
	idx = (unsigned int)off;
	status = psa_its_set(SLOT_UID(idx), sizeof(buf), buf, 0);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Floor slot %u: write failed (%d)", idx, status);
		return -EIO;
	}

	*s = (struct slot){.id = *id, .counter = counter, .used = true};

	return 0;
}

int llext_auth_floor_slot_get(unsigned int slot, struct llext_auth_identity *id,
			      uint32_t *counter)
{
	int ret;

	k_mutex_lock(&llext_lock, K_FOREVER);

	ret = load_cache();
	if (ret != 0) {
		goto out;
	}

	if (slot >= SLOTS) {
		ret = -EINVAL;
		goto out;
	}

	if (!slots[slot].used) {
		ret = -ENOENT;
		goto out;
	}

	*id = slots[slot].id;
	*counter = slots[slot].counter;

out:
	k_mutex_unlock(&llext_lock);

	return ret;
}
