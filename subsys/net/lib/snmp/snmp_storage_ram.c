/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The storage in RAM that the agent uses until the application registers
 * its own.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_SNMP_MIB2_SYSTEM)
static uint8_t sys_name[CONFIG_SNMP_SYS_STRING_MAX_LEN];
static uint8_t sys_contact[CONFIG_SNMP_SYS_STRING_MAX_LEN];
static uint8_t sys_location[CONFIG_SNMP_SYS_STRING_MAX_LEN];
#endif
static uint8_t authen_traps;
#if defined(CONFIG_SNMP_FRAMEWORK_MIB)
static uint8_t engine_boots[sizeof(uint32_t)];
#endif

/* The variable of an item and how much of it holds a value. Nothing is
 * stored for an item until it is first written.
 */
struct ram_item {
	uint8_t *data;
	uint8_t size;
	uint8_t len;
	bool stored;
};

static struct ram_item ram_items[] = {
#if defined(CONFIG_SNMP_MIB2_SYSTEM)
	[SNMP_STORAGE_SYS_NAME] = {sys_name, sizeof(sys_name)},
	[SNMP_STORAGE_SYS_CONTACT] = {sys_contact, sizeof(sys_contact)},
	[SNMP_STORAGE_SYS_LOCATION] = {sys_location, sizeof(sys_location)},
#endif
	[SNMP_STORAGE_AUTHEN_TRAPS] = {&authen_traps, sizeof(authen_traps)},
#if defined(CONFIG_SNMP_FRAMEWORK_MIB)
	[SNMP_STORAGE_ENGINE_BOOTS] = {engine_boots, sizeof(engine_boots)},
#endif
};
static K_MUTEX_DEFINE(ram_lock);

static int ram_load(enum snmp_storage_item item, void *buf, size_t size)
{
	int ret = -ENOENT;

	k_mutex_lock(&ram_lock, K_FOREVER);

	if ((size_t)item < ARRAY_SIZE(ram_items) && ram_items[item].stored) {
		if (ram_items[item].len > size) {
			ret = -EMSGSIZE;
		} else {
			memcpy(buf, ram_items[item].data, ram_items[item].len);
			ret = ram_items[item].len;
		}
	}

	k_mutex_unlock(&ram_lock);

	return ret;
}

static int ram_store(enum snmp_storage_item item, const void *data, size_t len)
{
	/* An item of a group that is not built has no variable. */
	if ((size_t)item >= ARRAY_SIZE(ram_items) || ram_items[item].data == NULL ||
	    len > ram_items[item].size) {
		return -EINVAL;
	}

	k_mutex_lock(&ram_lock, K_FOREVER);
	memcpy(ram_items[item].data, data, len);
	ram_items[item].len = (uint8_t)len;
	ram_items[item].stored = true;
	k_mutex_unlock(&ram_lock);

	return 0;
}

const struct snmp_storage snmp_storage_ram = {.load = ram_load, .store = ram_store};
