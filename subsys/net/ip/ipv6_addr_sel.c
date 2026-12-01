/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* IPv6 default address selection policy, RFC 6724 as updated by RFC 10076 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_ipv6_addr_sel, CONFIG_NET_IPV6_LOG_LEVEL);

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>

#include "net_private.h"
#include "ipv6.h"
#include "ipv6_addr_sel.h"

struct addr_sel_policy {
	uint8_t prefix[NET_IPV6_ADDR_SIZE];
	uint8_t len;
	uint8_t precedence;
	uint8_t label;
};

/* Default policy table, RFC 6724 ch 2.1 with the values of RFC 10076
 * ch 3.1 Table 1. The known-local ULA row of Table 1 is not a fixed prefix,
 * it is added in a later lookup step.
 */
static const struct addr_sel_policy policy_table[] = {
	/* ::1/128 */
	{ .prefix = { [15] = 0x01 }, .len = 128, .precedence = 50, .label = 0 },
	/* ::/0 */
	{ .prefix = { 0 }, .len = 0, .precedence = 40, .label = 1 },
	/* fc00::/7 */
	{ .prefix = { 0xfc }, .len = 7, .precedence = 30, .label = 13 },
	/* ::ffff:0:0/96 */
	{ .prefix = { [10] = 0xff, [11] = 0xff }, .len = 96, .precedence = 20, .label = 4 },
	/* 2002::/16 */
	{ .prefix = { 0x20, 0x02 }, .len = 16, .precedence = 5, .label = 2 },
	/* 2001::/32 */
	{ .prefix = { 0x20, 0x01 }, .len = 32, .precedence = 5, .label = 5 },
	/* ::/96 */
	{ .prefix = { 0 }, .len = 96, .precedence = 1, .label = 3 },
	/* fec0::/10 */
	{ .prefix = { 0xfe, 0xc0 }, .len = 10, .precedence = 1, .label = 11 },
	/* 3ffe::/16 */
	{ .prefix = { 0x3f, 0xfe }, .len = 16, .precedence = 1, .label = 12 },
};

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL) || \
	defined(CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP)
/* Uptime in ms when the lifetime ends, 0 if it has ended already */
static int64_t lifetime_to_expiry(uint32_t lifetime, int64_t now)
{
	if (lifetime == 0U) {
		return 0;
	}

	if (lifetime == NET_IPV6_ND_INFINITE_LIFETIME) {
		return INT64_MAX;
	}

	return now + (int64_t)lifetime * MSEC_PER_SEC;
}
#endif

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL)

/* RFC 10076 ch 3.3: known-local ULA prefixes are within fd00::/8, PIOs and
 * interface addresses give a /48 prefix (rules 4 and 5) and an RIO is used
 * if it is /40 or longer (rule 3).
 */
#define KNOWN_LOCAL_ULA_LEN     8U
#define KNOWN_LOCAL_ASSUMED_LEN 48U
#define KNOWN_LOCAL_RIO_MIN_LEN 40U
#define KNOWN_LOCAL_ADDR_LEN    64U

enum known_local_type {
	/* Prefix of a PIO, or the /64 of interface addresses */
	KNOWN_LOCAL_PIO,
	/* Prefix of an RIO, there is one entry for each router */
	KNOWN_LOCAL_RIO,
	/* Prefix of a PIO that has been seen only in Router Advertisements
	 * of SNAC routers. It is not known-local, the entry tells which
	 * addresses rule 5 does not use.
	 */
	KNOWN_LOCAL_SNAC,
};

/* What the conceptual known-local ULA prefix list of RFC 10076 ch 3.3 is made
 * of. The prefixes are stored as they were learned, and the list is worked
 * out from them when it is read, see known_local_get().
 */
struct known_local {
	struct net_in6_addr prefix;
	/* Router that sent the RIO */
	struct net_in6_addr router;
	struct net_if *iface;
	/* Uptime in ms when the PIO or the RIO becomes invalid, 0 if there is
	 * none.
	 */
	int64_t expiry;
	enum known_local_type type;
	uint8_t len;
	/* An address that counts for rule 5 is within the prefix, or for
	 * KNOWN_LOCAL_SNAC, an address made from the PIO.
	 */
	bool from_addr;
	/* For KNOWN_LOCAL_PIO, the prefix has been seen in a PIO of a router
	 * that is not a SNAC router.
	 */
	bool pio_seen;
};

/* The list is for the whole node, as the policy table is */
static struct known_local known_local_list[CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL_COUNT];
/* Taken last, so that it can be taken with an interface locked */
static K_MUTEX_DEFINE(known_local_lock);
static atomic_t known_local_disabled;
/* The list has been found full, and that has been logged. Cleared when there
 * is room for a new entry again, so that the warning is not repeated for
 * every RA.
 */
static bool known_local_full;

/* An entry whose sources are all gone is removed, rule 7 */
static bool known_local_is_used(const struct known_local *entry, int64_t now)
{
	return entry->from_addr || entry->expiry > now;
}

/* Find an entry, or allocate one if alloc is set. The router is NULL if the
 * entry is not for an RIO. Called with known_local_lock held.
 */
static struct known_local *known_local_find(enum known_local_type type,
					    struct net_if *iface,
					    const struct net_in6_addr *router,
					    const struct net_in6_addr *prefix,
					    uint8_t len, int64_t now, bool alloc)
{
	struct known_local *unused = NULL;

	ARRAY_FOR_EACH_PTR(known_local_list, entry) {
		if (!known_local_is_used(entry, now)) {
			if (unused == NULL) {
				unused = entry;
			}

			continue;
		}

		if (entry->type == type && entry->iface == iface && entry->len == len &&
		    net_ipv6_addr_cmp(&entry->prefix, prefix) &&
		    (router == NULL || net_ipv6_addr_cmp(&entry->router, router))) {
			return entry;
		}
	}

	if (!alloc) {
		return NULL;
	}

	if (unused == NULL) {
		if (!known_local_full) {
			known_local_full = true;
			NET_WARN("No room for known-local prefix %s/%u, list of %d is full",
				 net_sprint_ipv6_addr(prefix), len,
				 CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL_COUNT);
		}

		return NULL;
	}

	known_local_full = false;

	*unused = (struct known_local){
		.prefix = *prefix,
		.iface = iface,
		.type = type,
		.len = len,
	};

	if (router != NULL) {
		unused->router = *router;
	}

	return unused;
}

/* Is the prefix of the entry within the prefix of an RIO. Called with
 * known_local_lock held.
 */
static bool known_local_is_covered(const struct known_local *entry, int64_t now)
{
	ARRAY_FOR_EACH_PTR(known_local_list, rio) {
		if (rio->type == KNOWN_LOCAL_RIO && rio->expiry > now &&
		    rio->len <= entry->len &&
		    net_ipv6_is_prefix(entry->prefix.s6_addr, rio->prefix.s6_addr, rio->len)) {
			return true;
		}
	}

	return false;
}

/* Get the known-local ULA prefix that the entry gives. Called with
 * known_local_lock held.
 */
static bool known_local_get(const struct known_local *entry, int64_t now,
			    struct net_in6_addr *prefix, uint8_t *len)
{
	if (entry->type == KNOWN_LOCAL_SNAC || !known_local_is_used(entry, now)) {
		return false;
	}

	if (entry->type == KNOWN_LOCAL_RIO) {
		*prefix = entry->prefix;
		*len = entry->len;

		return true;
	}

	/* The RIOs are preferred over the length assumed for the PIOs and the
	 * addresses (rule 2), which are added only if the list does not cover
	 * them already (rules 4 and 5).
	 */
	if (known_local_is_covered(entry, now)) {
		return false;
	}

	net_ipv6_addr_prefix_mask(entry->prefix.s6_addr, prefix->s6_addr,
				  KNOWN_LOCAL_ASSUMED_LEN);
	*len = KNOWN_LOCAL_ASSUMED_LEN;

	return true;
}

void net_ipv6_addr_sel_known_local_pio(struct net_if *iface,
				       const struct net_in6_addr *prefix,
				       uint8_t prefix_len, uint32_t lifetime,
				       bool is_snac)
{
	int64_t now = k_uptime_get();
	int64_t expiry = lifetime_to_expiry(lifetime, now);
	struct known_local *pio;
	struct known_local *snac;
	struct net_in6_addr masked;

	if (prefix_len < KNOWN_LOCAL_ULA_LEN || prefix_len > 128U ||
	    !net_ipv6_is_ula_addr(prefix)) {
		return;
	}

	net_ipv6_addr_prefix_mask(prefix->s6_addr, masked.s6_addr, prefix_len);

	(void)k_mutex_lock(&known_local_lock, K_FOREVER);

	if (is_snac) {
		/* Rule 1 ignores the PIO, but rule 5 needs its prefix if it
		 * has been seen only from SNAC routers.
		 */
		pio = known_local_find(KNOWN_LOCAL_PIO, iface, NULL, &masked, prefix_len,
				       now, false);
		if (pio == NULL || !pio->pio_seen) {
			snac = known_local_find(KNOWN_LOCAL_SNAC, iface, NULL, &masked,
						prefix_len, now, expiry != 0);
			if (snac != NULL) {
				snac->expiry = expiry;
			}
		}
	} else {
		/* The prefix has now been seen from a router that is not a
		 * SNAC router.
		 */
		snac = known_local_find(KNOWN_LOCAL_SNAC, iface, NULL, &masked, prefix_len,
					now, false);
		if (snac != NULL) {
			snac->expiry = 0;
			snac->from_addr = false;
		}

		/* Rule 4 */
		pio = known_local_find(KNOWN_LOCAL_PIO, iface, NULL, &masked, prefix_len,
				       now, expiry != 0);
		if (pio != NULL) {
			pio->expiry = expiry;
			pio->pio_seen = true;
		}
	}

	(void)k_mutex_unlock(&known_local_lock);

	/* Which interface addresses rule 5 uses may have changed */
	net_ipv6_addr_sel_known_local_sync(iface);
}

void net_ipv6_addr_sel_known_local_rio(struct net_if *iface,
				       const struct net_in6_addr *router,
				       const struct net_in6_addr *prefix,
				       uint8_t prefix_len, uint32_t lifetime,
				       bool is_snac)
{
	int64_t now = k_uptime_get();
	int64_t expiry = lifetime_to_expiry(lifetime, now);
	struct net_in6_addr masked;
	struct known_local *entry;

	/* Rule 1 ignores the RIOs from SNAC routers and rule 3 the ones
	 * shorter than /40.
	 */
	if (is_snac || prefix_len < KNOWN_LOCAL_RIO_MIN_LEN || prefix_len > 128U ||
	    !net_ipv6_is_ula_addr(prefix)) {
		return;
	}

	net_ipv6_addr_prefix_mask(prefix->s6_addr, masked.s6_addr, prefix_len);

	(void)k_mutex_lock(&known_local_lock, K_FOREVER);

	entry = known_local_find(KNOWN_LOCAL_RIO, iface, router, &masked, prefix_len, now,
				 expiry != 0);
	if (entry != NULL) {
		entry->expiry = expiry;
	}

	(void)k_mutex_unlock(&known_local_lock);
}

void net_ipv6_addr_sel_known_local_clear(struct net_if *iface)
{
	(void)k_mutex_lock(&known_local_lock, K_FOREVER);

	ARRAY_FOR_EACH_PTR(known_local_list, entry) {
		if (entry->iface == iface) {
			entry->expiry = 0;
			entry->pio_seen = false;
		}
	}

	(void)k_mutex_unlock(&known_local_lock);
}

/* Was the address made from a PIO that has been seen only from SNAC routers.
 * Called with known_local_lock held.
 */
static bool known_local_is_snac_addr(struct net_if *iface,
				     const struct net_if_addr *ifaddr, int64_t now)
{
	if (ifaddr->addr_type != NET_ADDR_AUTOCONF) {
		return false;
	}

	ARRAY_FOR_EACH_PTR(known_local_list, entry) {
		if (entry->type == KNOWN_LOCAL_SNAC && entry->iface == iface &&
		    known_local_is_used(entry, now) &&
		    net_ipv6_is_prefix(ifaddr->address.in6_addr.s6_addr,
				       entry->prefix.s6_addr, entry->len)) {
			return true;
		}
	}

	return false;
}

/* Does rule 5 use the address. Called with known_local_lock held. */
static bool known_local_use_addr(struct net_if *iface, const struct net_if_addr *ifaddr,
				 int64_t now)
{
	return ifaddr->is_used && ifaddr->is_added &&
	       net_ipv6_is_ula_addr(&ifaddr->address.in6_addr) &&
	       !known_local_is_snac_addr(iface, ifaddr, now);
}

/* Is an address of the interface behind the entry. Called with
 * known_local_lock held.
 */
static bool known_local_has_addr(const struct known_local *entry,
				 const struct net_if_ipv6 *ipv6, int64_t now)
{
	if (entry->type == KNOWN_LOCAL_RIO ||
	    (entry->type == KNOWN_LOCAL_PIO && entry->len != KNOWN_LOCAL_ADDR_LEN)) {
		return false;
	}

	ARRAY_FOR_EACH_PTR(ipv6->unicast, ifaddr) {
		if (!ifaddr->is_used ||
		    !net_ipv6_is_prefix(ifaddr->address.in6_addr.s6_addr,
					entry->prefix.s6_addr, entry->len)) {
			continue;
		}

		if (entry->type == KNOWN_LOCAL_SNAC) {
			if (ifaddr->addr_type == NET_ADDR_AUTOCONF) {
				return true;
			}
		} else if (known_local_use_addr(entry->iface, ifaddr, now)) {
			return true;
		}
	}

	return false;
}

void net_ipv6_addr_sel_known_local_sync(struct net_if *iface)
{
	int64_t now = k_uptime_get();
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;

	(void)k_mutex_lock(&known_local_lock, K_FOREVER);

	ARRAY_FOR_EACH_PTR(known_local_list, entry) {
		if (entry->iface == iface && known_local_is_used(entry, now)) {
			entry->from_addr = ipv6 != NULL &&
					   known_local_has_addr(entry, ipv6, now);
		}
	}

	if (ipv6 == NULL) {
		goto out;
	}

	ARRAY_FOR_EACH_PTR(ipv6->unicast, ifaddr) {
		struct net_in6_addr prefix;
		struct known_local *entry;

		if (!known_local_use_addr(iface, ifaddr, now)) {
			continue;
		}

		net_ipv6_addr_prefix_mask(ifaddr->address.in6_addr.s6_addr, prefix.s6_addr,
					  KNOWN_LOCAL_ADDR_LEN);

		entry = known_local_find(KNOWN_LOCAL_PIO, iface, NULL, &prefix,
					 KNOWN_LOCAL_ADDR_LEN, now, true);
		if (entry != NULL) {
			entry->from_addr = true;
		}
	}

out:
	(void)k_mutex_unlock(&known_local_lock);
	net_if_unlock(iface);
}

static bool known_local_match(const struct net_in6_addr *addr)
{
	int64_t now = k_uptime_get();
	bool found = false;

	if (atomic_get(&known_local_disabled) != 0 || !net_ipv6_is_ula_addr(addr)) {
		return false;
	}

	(void)k_mutex_lock(&known_local_lock, K_FOREVER);

	ARRAY_FOR_EACH_PTR(known_local_list, entry) {
		struct net_in6_addr prefix;
		uint8_t len;

		if (known_local_get(entry, now, &prefix, &len) &&
		    net_ipv6_is_prefix(addr->s6_addr, prefix.s6_addr, len)) {
			found = true;
			break;
		}
	}

	(void)k_mutex_unlock(&known_local_lock);

	return found;
}

/* Get the known-local ULA prefix of an entry and all the sources it has on
 * the interface, unless an earlier entry gives the same prefix. Called with
 * known_local_lock held.
 */
static bool known_local_get_merged(size_t idx, int64_t now, struct net_in6_addr *prefix,
				   uint8_t *len, uint8_t *sources)
{
	if (!known_local_get(&known_local_list[idx], now, prefix, len)) {
		return false;
	}

	*sources = 0U;

	ARRAY_FOR_EACH(known_local_list, i) {
		const struct known_local *other = &known_local_list[i];
		struct net_in6_addr other_prefix;
		uint8_t other_len;

		if (other->iface != known_local_list[idx].iface ||
		    !known_local_get(other, now, &other_prefix, &other_len) ||
		    other_len != *len || !net_ipv6_addr_cmp(&other_prefix, prefix)) {
			continue;
		}

		if (i < idx) {
			return false;
		}

		if (other->expiry > now) {
			*sources |= other->type == KNOWN_LOCAL_RIO ?
				    NET_ADDR_SEL_KNOWN_LOCAL_RIO :
				    NET_ADDR_SEL_KNOWN_LOCAL_PIO;
		}

		if (other->from_addr) {
			*sources |= NET_ADDR_SEL_KNOWN_LOCAL_ADDR;
		}
	}

	return true;
}

int net_ipv6_addr_sel_known_local_foreach(net_ipv6_addr_sel_known_local_cb_t cb,
					  void *user_data)
{
	int count = 0;

	ARRAY_FOR_EACH(known_local_list, i) {
		int64_t now = k_uptime_get();
		struct net_in6_addr prefix;
		struct net_if *iface;
		uint8_t sources;
		uint8_t len;
		bool found;

		(void)k_mutex_lock(&known_local_lock, K_FOREVER);
		found = known_local_get_merged(i, now, &prefix, &len, &sources);
		iface = known_local_list[i].iface;
		(void)k_mutex_unlock(&known_local_lock);

		if (found) {
			cb(iface, &prefix, len, sources, user_data);
			count++;
		}
	}

	return count;
}

int net_ipv6_addr_sel_known_local_enable(bool enable)
{
	atomic_set(&known_local_disabled, enable ? 0 : 1);

	return 0;
}

bool net_ipv6_addr_sel_known_local_is_enabled(void)
{
	return atomic_get(&known_local_disabled) == 0;
}

#else
static inline bool known_local_match(const struct net_in6_addr *addr)
{
	ARG_UNUSED(addr);

	return false;
}
#endif /* CONFIG_NET_IPV6_ADDR_SELECTION_KNOWN_LOCAL */

#if defined(CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP)

/* Prefix advertised by a router in a PIO. The router is known by its address,
 * as a router that is not a default router can be the next hop of a route.
 */
struct router_prefix {
	struct net_in6_addr prefix;
	struct net_in6_addr router;
	struct net_if *iface;
	/* Uptime in ms when the PIO becomes invalid */
	int64_t expiry;
	uint8_t len;
	/* The router has been removed from the default routers. The entry is
	 * still used, as the address made from the prefix stays, but it is the
	 * first one to be replaced when the table is full.
	 */
	bool router_removed;
};

static struct router_prefix router_prefixes[CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP_COUNT];
static struct k_spinlock router_prefixes_lock;
/* The table has been found full, and that has been logged. Cleared when there
 * is room for a new entry again, so that the warning is not repeated for
 * every RA.
 */
static bool router_prefixes_full;

void net_ipv6_addr_sel_router_prefix_update(struct net_if *iface,
					    const struct net_in6_addr *router,
					    const struct net_in6_addr *prefix,
					    uint8_t prefix_len, uint32_t lifetime)
{
	int64_t now = k_uptime_get();
	int64_t expiry = lifetime_to_expiry(lifetime, now);
	struct router_prefix *found = NULL;
	struct router_prefix *unused = NULL;
	struct router_prefix *removed = NULL;
	struct net_in6_addr masked;
	bool warn = false;
	k_spinlock_key_t key;

	if (prefix_len == 0U || prefix_len > 128U) {
		return;
	}

	net_ipv6_addr_prefix_mask(prefix->s6_addr, masked.s6_addr, prefix_len);

	key = k_spin_lock(&router_prefixes_lock);

	ARRAY_FOR_EACH_PTR(router_prefixes, entry) {
		if (entry->expiry <= now) {
			if (unused == NULL) {
				unused = entry;
			}

			continue;
		}

		if (entry->iface == iface && entry->len == prefix_len &&
		    net_ipv6_addr_cmp(&entry->router, router) &&
		    net_ipv6_addr_cmp(&entry->prefix, &masked)) {
			found = entry;
			break;
		}

		if (entry->router_removed && removed == NULL) {
			removed = entry;
		}
	}

	if (found == NULL && expiry != 0) {
		/* A prefix of a router that is still a default router is
		 * kept rather than one of a router that has been removed.
		 */
		found = unused != NULL ? unused : removed;

		if (unused != NULL) {
			router_prefixes_full = false;
		} else if (removed == NULL && !router_prefixes_full) {
			router_prefixes_full = true;
			warn = true;
		}
	}

	if (found != NULL) {
		*found = (struct router_prefix){
			.prefix = masked,
			.router = *router,
			.iface = iface,
			.expiry = expiry,
			.len = prefix_len,
		};
	}

	k_spin_unlock(&router_prefixes_lock, key);

	if (warn) {
		NET_WARN("No room for router prefix %s/%u, table of %d is full",
			 net_sprint_ipv6_addr(&masked), prefix_len,
			 CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP_COUNT);
	}
}

void net_ipv6_addr_sel_router_prefix_match(struct net_if *iface,
					   const struct net_in6_addr *addr,
					   struct net_if *nexthop_iface,
					   const struct net_in6_addr *nexthop,
					   bool *by_nexthop, bool *by_other)
{
	int64_t now = k_uptime_get();
	k_spinlock_key_t key;

	*by_nexthop = false;
	*by_other = false;

	key = k_spin_lock(&router_prefixes_lock);

	ARRAY_FOR_EACH_PTR(router_prefixes, entry) {
		if (entry->expiry <= now || entry->iface != iface ||
		    !net_ipv6_is_prefix(addr->s6_addr, entry->prefix.s6_addr, entry->len)) {
			continue;
		}

		if (iface == nexthop_iface && net_ipv6_addr_cmp(&entry->router, nexthop)) {
			*by_nexthop = true;
		} else {
			*by_other = true;
		}
	}

	k_spin_unlock(&router_prefixes_lock, key);
}

void net_ipv6_addr_sel_router_removed(struct net_if *iface,
				      const struct net_in6_addr *router)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&router_prefixes_lock);

	ARRAY_FOR_EACH_PTR(router_prefixes, entry) {
		if (entry->iface == iface && net_ipv6_addr_cmp(&entry->router, router)) {
			entry->router_removed = true;
		}
	}

	k_spin_unlock(&router_prefixes_lock, key);
}

void net_ipv6_addr_sel_router_prefix_clear(struct net_if *iface)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&router_prefixes_lock);

	ARRAY_FOR_EACH_PTR(router_prefixes, entry) {
		if (entry->iface == iface) {
			entry->expiry = 0;
		}
	}

	k_spin_unlock(&router_prefixes_lock, key);
}

#endif /* CONFIG_NET_IPV6_ADDR_SELECTION_NEXTHOP */

void net_ipv6_addr_sel_policy(const struct net_in6_addr *addr,
			      uint8_t *precedence, uint8_t *label)
{
	const struct addr_sel_policy *best = NULL;

	/* Known-local ULA prefixes, RFC 10076 ch 3.3 rule 6 */
	if (known_local_match(addr)) {
		if (precedence != NULL) {
			*precedence = NET_ADDR_SEL_KNOWN_LOCAL_PRECEDENCE;
		}

		if (label != NULL) {
			*label = NET_ADDR_SEL_KNOWN_LOCAL_LABEL;
		}

		return;
	}

	ARRAY_FOR_EACH_PTR(policy_table, entry) {
		if (best != NULL && entry->len <= best->len) {
			continue;
		}

		if (net_ipv6_is_prefix(addr->s6_addr, entry->prefix, entry->len)) {
			best = entry;
		}
	}

	/* ::/0 matches every address */
	__ASSERT_NO_MSG(best != NULL);

	if (precedence != NULL) {
		*precedence = best->precedence;
	}

	if (label != NULL) {
		*label = best->label;
	}
}

void net_ipv4_addr_sel_policy(const struct net_in_addr *addr,
			      uint8_t *precedence, uint8_t *label)
{
	struct net_in6_addr mapped;

	net_ipv6_addr_create_v4_mapped(addr, &mapped);
	net_ipv6_addr_sel_policy(&mapped, precedence, label);
}

void net_ipv6_addr_sel_policy_foreach(net_ipv6_addr_sel_policy_cb_t cb, void *user_data)
{
	ARRAY_FOR_EACH_PTR(policy_table, entry) {
		struct net_in6_addr prefix;

		memcpy(prefix.s6_addr, entry->prefix, sizeof(prefix.s6_addr));
		cb(&prefix, entry->len, entry->precedence, entry->label, user_data);
	}
}

uint8_t net_ipv4_addr_sel_scope(const struct net_in_addr *addr)
{
	/* RFC 6724 ch 3.2: auto-configuration and loopback addresses are
	 * link-local, all other IPv4 addresses are global.
	 */
	if (net_ipv4_is_ll_addr(addr) || net_ipv4_is_addr_loopback(addr)) {
		return NET_ADDR_SEL_SCOPE_LINK_LOCAL;
	}

	return NET_ADDR_SEL_SCOPE_GLOBAL;
}

uint8_t net_ipv6_addr_sel_scope(const struct net_in6_addr *addr)
{
	if (net_ipv6_is_addr_mcast(addr)) {
		return addr->s6_addr[1] & 0x0fU;
	}

	/* The loopback address is treated as link-local, RFC 4007 ch 4 */
	if (net_ipv6_is_ll_addr(addr) || net_ipv6_is_addr_loopback(addr)) {
		return NET_ADDR_SEL_SCOPE_LINK_LOCAL;
	}

	if (net_ipv6_is_sl_addr(addr)) {
		return NET_ADDR_SEL_SCOPE_SITE_LOCAL;
	}

	if (net_ipv6_addr_is_v4_mapped(addr)) {
		struct net_in_addr addr4;

		net_ipv6_addr_get_v4_mapped(addr, &addr4);

		return net_ipv4_addr_sel_scope(&addr4);
	}

	/* ULAs are global scope too, RFC 6724 ch 3.1 */
	return NET_ADDR_SEL_SCOPE_GLOBAL;
}

uint8_t net_addr_sel_common_prefix_len(const uint8_t *a, const uint8_t *b,
				       uint8_t max_bits)
{
	uint8_t len = 0U;

	while (len < max_bits) {
		uint8_t diff = a[len / 8U] ^ b[len / 8U];

		if (diff == 0U) {
			len += 8U;
			continue;
		}

		/* Count the equal leading bits of this byte */
		while ((diff & 0x80U) == 0U) {
			diff <<= 1;
			len++;
		}

		break;
	}

	return MIN(len, max_bits);
}
