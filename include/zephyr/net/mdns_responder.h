/*
 * Copyright (c) 2023 Nordic Semiconductor ASA.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/** @file
 * @brief mDNS responder API
 *
 * This file contains the mDNS responder API. These APIs are used by the
 * to register mDNS records.
 */

#ifndef ZEPHYR_INCLUDE_NET_MDNS_RESPONDER_H_
#define ZEPHYR_INCLUDE_NET_MDNS_RESPONDER_H_

#include <stddef.h>
#include <errno.h>
#include <zephyr/net/dns_sd.h>
#include <zephyr/net/net_if.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register continuous memory of @ref dns_sd_rec records.
 *
 * mDNS responder will start with iteration over mDNS records registered using
 * @ref DNS_SD_REGISTER_SERVICE (if any) and then go over external records.
 *
 * @param records A pointer to an array of mDNS records. It is stored internally
 *                without copying the content so it must be kept valid. Pass
 *                NULL together with a zero @p count to unregister the records,
 *                e.g. before freeing the memory block. The call waits for a
 *                response in progress to stop using the records.
 * @param count The number of elements, zero only when @p records is NULL.
 * @return 0 for OK; -EINVAL if @p records is NULL and @p count is not zero,
 *         or if @p records is not NULL and @p count is zero.
 */
int mdns_responder_set_ext_records(const struct dns_sd_rec *records, size_t count);

/**
 * @brief Callback used while iterating over the external mDNS records.
 *
 * @param record An external record, as registered.
 * @param user_data The pointer given to mdns_responder_foreach_ext_record().
 */
typedef void (*mdns_responder_ext_record_cb_t)(const struct dns_sd_rec *record, void *user_data);

/**
 * @brief Go through the records registered with mdns_responder_set_ext_records().
 *
 * Other threads can't replace or unregister the records during the walk: the
 * callback runs with the lock held that mdns_responder_set_ext_records() takes.
 * It must not call that function itself (if it does, the walk goes on over the
 * array it started with), and should return quickly, since queries that need
 * the records wait for it.
 *
 * @param cb A callback called for each record, in the order of the array.
 * @param user_data A pointer passed to @p cb.
 * @return The number of records the callback was called for, or -EINVAL if
 *         @p cb is NULL.
 */
int mdns_responder_foreach_ext_record(mdns_responder_ext_record_cb_t cb, void *user_data);

#if defined(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL) || defined(__DOXYGEN__)
/**
 * @brief Enable the mDNS responder on a specific network interface at runtime.
 *
 * The runtime setting overrides the build-time interface policy
 * (@kconfig{CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL} and friends) for the given
 * interface. The responder listener sockets and multicast group memberships
 * are reconfigured so that queries arriving on the interface are answered.
 *
 * @kconfig_dep{CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL}
 *
 * @param iface Network interface to enable the responder on.
 *
 * @return 0 for OK; -EINVAL if @p iface is NULL; -ERANGE if the interface
 *         index is out of range; -ENOTSUP if runtime control is not enabled.
 */
int mdns_responder_enable_iface(struct net_if *iface);

/**
 * @brief Disable the mDNS responder on a specific network interface at runtime.
 *
 * The runtime setting overrides the build-time interface policy for the given
 * interface. The listener socket bound to the interface is closed and its mDNS
 * multicast group memberships are left, so no further queries are answered on
 * that interface.
 *
 * @kconfig_dep{CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL}
 *
 * @param iface Network interface to disable the responder on.
 *
 * @return 0 for OK; -EINVAL if @p iface is NULL; -ERANGE if the interface
 *         index is out of range; -ENOTSUP if runtime control is not enabled.
 */
int mdns_responder_disable_iface(struct net_if *iface);

#else /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL */

static inline int mdns_responder_enable_iface(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return -ENOTSUP;
}

static inline int mdns_responder_disable_iface(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return -ENOTSUP;
}

#endif /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL || __DOXYGEN__ */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_NET_MDNS_RESPONDER_H_ */
