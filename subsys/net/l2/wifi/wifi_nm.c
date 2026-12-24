/*
 * Copyright (c) 2023 Nordic Semiconductor ASA.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(wifi_nm, CONFIG_WIFI_NM_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/net/wifi_nm.h>

/* Used to protect nm data */
static K_MUTEX_DEFINE(wifi_nm_lock);

struct wifi_nm_instance *wifi_nm_get_instance(const char *name)
{
	STRUCT_SECTION_FOREACH(wifi_nm_instance, nm) {
		if (!strcmp(nm->name, name)) {
			return nm;
		}
	}

	return NULL;
}

struct wifi_nm_instance *wifi_nm_get_instance_iface(struct net_if *iface)
{
	if (!iface || !net_if_is_wifi(iface)) {
		return NULL;
	}

	k_mutex_lock(&wifi_nm_lock, K_FOREVER);
	STRUCT_SECTION_FOREACH(wifi_nm_instance, nm) {
		for (int i = 0; i < CONFIG_WIFI_NM_MAX_MANAGED_INTERFACES; i++) {
			if (nm->mgd_ifaces[i].iface == iface) {
				k_mutex_unlock(&wifi_nm_lock);
				return nm;
			}
		}
	}
	k_mutex_unlock(&wifi_nm_lock);

	return NULL;
}

unsigned char wifi_nm_get_type_iface(struct net_if *iface)
{
	if (!iface || !net_if_is_wifi(iface)) {
		return 0;
	}

	k_mutex_lock(&wifi_nm_lock, K_FOREVER);
	STRUCT_SECTION_FOREACH(wifi_nm_instance, nm) {
		for (int i = 0; i < CONFIG_WIFI_NM_MAX_MANAGED_INTERFACES; i++) {
			if (nm->mgd_ifaces[i].iface == iface) {
				k_mutex_unlock(&wifi_nm_lock);
				return nm->mgd_ifaces[i].type;
			}
		}
	}

	k_mutex_unlock(&wifi_nm_lock);
	return 0;
}

bool wifi_nm_iface_is_sta(struct net_if *iface)
{
	return wifi_nm_get_type_iface(iface) & BIT(WIFI_TYPE_STA);
}

bool wifi_nm_iface_is_sap(struct net_if *iface)
{
	return wifi_nm_get_type_iface(iface) & BIT(WIFI_TYPE_SAP);
}

int wifi_nm_register_mgd_iface(struct wifi_nm_instance *nm, struct net_if *iface)
{
	if (!nm || !iface) {
		return -EINVAL;
	}

	if (!net_if_is_wifi(iface)) {
		return -ENOTSUP;
	}

	k_mutex_lock(&wifi_nm_lock, K_FOREVER);
	for (int i = 0; i < CONFIG_WIFI_NM_MAX_MANAGED_INTERFACES; i++) {
		if (nm->mgd_ifaces[i].iface == iface) {
			k_mutex_unlock(&wifi_nm_lock);
			return 0;
		}

		if (!nm->mgd_ifaces[i].iface) {
			nm->mgd_ifaces[i].iface = iface;
			k_mutex_unlock(&wifi_nm_lock);
			return 0;
		}
	}
	k_mutex_unlock(&wifi_nm_lock);

	return -ENOMEM;
}

int wifi_nm_register_mgd_type_iface(struct wifi_nm_instance *nm,
		enum wifi_nm_iface_type type, struct net_if *iface)
{
	int free_index = -1;

	if (!nm || !iface) {
		return -EINVAL;
	}

	if ((unsigned int)type >= (unsigned int)WIFI_TYPE_MAX) {
		return -EINVAL;
	}

	if (!net_if_is_wifi(iface)) {
		return -ENOTSUP;
	}

	k_mutex_lock(&wifi_nm_lock, K_FOREVER);
	/* Scan the whole table before falling back to a free slot, so a hole left
	 * by a prior unregister doesn't cause this iface to be registered twice.
	 */
	for (int i = 0; i < CONFIG_WIFI_NM_MAX_MANAGED_INTERFACES; i++) {
		if (nm->mgd_ifaces[i].iface == iface) {
			/* A single interface can serve multiple roles (e.g. both
			 * STA and SAP in SoftAP-via-supplicant mode). Add the type
			 * to the existing entry instead of consuming another slot,
			 * so unregistration removes the interface in one step.
			 */
			nm->mgd_ifaces[i].type |= BIT(type);
			k_mutex_unlock(&wifi_nm_lock);
			return 0;
		}

		if (nm->mgd_ifaces[i].iface == NULL && free_index < 0) {
			free_index = i;
		}
	}

	if (free_index >= 0) {
		nm->mgd_ifaces[free_index].iface = iface;
		nm->mgd_ifaces[free_index].type = BIT(type);
		k_mutex_unlock(&wifi_nm_lock);
		return 0;
	}
	k_mutex_unlock(&wifi_nm_lock);

	return -ENOMEM;
}

int wifi_nm_unregister_mgd_iface(struct wifi_nm_instance *nm, struct net_if *iface)
{
	if (!nm || !iface) {
		return -EINVAL;
	}

	k_mutex_lock(&wifi_nm_lock, K_FOREVER);
	for (int i = 0; i < CONFIG_WIFI_NM_MAX_MANAGED_INTERFACES; i++) {
		if (nm->mgd_ifaces[i].iface == iface) {
			nm->mgd_ifaces[i].iface = NULL;
			nm->mgd_ifaces[i].type = 0;
			k_mutex_unlock(&wifi_nm_lock);
			return 0;
		}
	}
	k_mutex_unlock(&wifi_nm_lock);

	return -ENOENT;
}
