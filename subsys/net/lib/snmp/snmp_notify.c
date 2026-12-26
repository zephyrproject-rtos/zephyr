/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Notification originator: SNMPv2-Trap-PDUs of RFC 3416 and, for version 1
 * receivers, Trap-PDUs of RFC 1157 translated as RFC 3584 section 3.2
 * describes.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_snmp, CONFIG_SNMP_LOG_LEVEL);

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/snmp.h>
#include <zephyr/sys/util.h>

#include "mib2_snmp.h"
#include "snmp_agent.h"
#include "snmp_ber.h"
#include "snmp_notify.h"
#include "snmp_transport.h"
#include "snmp_vacm.h"
#include "snmp_varbind.h"

/* The standard notifications are snmpTraps.1 to snmpTraps.6 */
#define STANDARD_TRAP_COUNT 6U

/* coldStart and authenticationFailure of RFC 3418 */
#define SNMP_TRAP_COLD_START             1, 3, 6, 1, 6, 3, 1, 1, 5, 1
#define SNMP_TRAP_AUTHENTICATION_FAILURE 1, 3, 6, 1, 6, 3, 1, 1, 5, 5

static const uint32_t sys_uptime_instance[] = {1, 3, 6, 1, 2, 1, 1, 3, 0};
static const uint32_t snmp_trap_oid_instance[] = {1, 3, 6, 1, 6, 3, 1, 1, 4, 1, 0};

#define GENERIC_ENTERPRISE_SPECIFIC 6

/* Held to replace the receivers and while a notification is sent to them: one
 * notification at a time. A request takes it only to send a notification.
 */
static K_MUTEX_DEFINE(notify_lock);

static const struct snmp_notification_target *target_table;
static size_t target_count;
static int32_t request_id;

/* Size of an address of a family the agent has a socket for, 0 for any other. */
static size_t family_addrlen(net_sa_family_t family)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		return sizeof(struct net_sockaddr_in);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		return sizeof(struct net_sockaddr_in6);
	}

	return 0U;
}

static bool target_valid(const struct snmp_notification_target *target)
{
	size_t addrlen;
	size_t len;

	if (target->addr == NULL || target->security_name == NULL) {
		return false;
	}

	addrlen = family_addrlen(target->addr->sa_family);
	if (addrlen == 0U || target->addrlen < addrlen) {
		return false;
	}

	/* Only supported versions */
	if (!(IS_ENABLED(CONFIG_SNMP_V1) && target->version == SNMP_VERSION_V1) &&
	    !(IS_ENABLED(CONFIG_SNMP_V2C) && target->version == SNMP_VERSION_V2C)) {
		return false;
	}

	len = strlen(target->security_name);

	return len > 0U && len <= SNMP_SECURITY_NAME_MAX_LEN;
}

int snmp_agent_set_notification_targets(const struct snmp_notification_target *targets,
					size_t count)
{
	if (targets == NULL && count != 0U) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < count; i++) {
		if (!target_valid(&targets[i])) {
			return -EINVAL;
		}
	}

	/* Waits for the notification being sent. No request uses them. */
	(void)k_mutex_lock(&notify_lock, K_FOREVER);
	target_table = targets;
	target_count = count;
	(void)k_mutex_unlock(&notify_lock);

	return 0;
}

static uint32_t uptime_ticks(void)
{
	return (uint32_t)((k_uptime_get() - snmp_agent_start_uptime()) / 10);
}

/* Common framing: SEQUENCE { version, community, PDU }. Returns the message
 * length, or 0 when it does not fit.
 */
static size_t write_message(struct snmp_ber_writer *w, const struct snmp_notification_target *t,
			    const char *community, uint8_t pdu_tag, size_t pdu_content)
{
	size_t community_len = strlen(community);
	size_t msg_content = snmp_ber_sizeof_int32((int32_t)t->version) +
			     snmp_ber_sizeof_octets(community_len) +
			     snmp_ber_sizeof_element(pdu_content);
	int ret;

	ret = snmp_ber_write_header(w, SNMP_BER_TAG_SEQUENCE, msg_content);
	if (ret == 0) {
		ret = snmp_ber_write_int32(w, (int32_t)t->version);
	}

	if (ret == 0) {
		ret = snmp_ber_write_octets(w, SNMP_BER_TAG_OCTET_STRING,
					    (const uint8_t *)community, community_len);
	}

	if (ret == 0) {
		ret = snmp_ber_write_header(w, pdu_tag, pdu_content);
	}

	return (ret == 0) ? snmp_ber_sizeof_element(msg_content) : 0U;
}

/* Encoded size of the application's bindings; every one was validated. */
static size_t bindings_size(const struct snmp_varbind *bindings, size_t count)
{
	size_t n = 0U;

	for (size_t i = 0U; i < count; i++) {
		n += snmp_varbind_size(bindings[i].oid, bindings[i].oid_len, &bindings[i].value);
	}

	return n;
}

static int write_bindings(struct snmp_ber_writer *w, const struct snmp_varbind *bindings,
			  size_t count)
{
	for (size_t i = 0U; i < count; i++) {
		int ret = snmp_varbind_write(w, bindings[i].oid, bindings[i].oid_len,
					     &bindings[i].value);

		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static bool bindings_have_counter64(const struct snmp_varbind *bindings, size_t count)
{
	for (size_t i = 0U; i < count; i++) {
		if (bindings[i].value.type == SNMP_TYPE_COUNTER64) {
			return true;
		}
	}

	return false;
}

/* An SNMPv2-Trap-PDU: sysUpTime.0, snmpTrapOID.0 and the bindings. */
struct trap_v2 {
	struct snmp_value uptime;
	struct snmp_value trap_oid;
	const struct snmp_varbind *bindings;
	size_t count;
	/* Sizes of the content of the binding list and of the PDU */
	size_t list;
	size_t pdu;
};

static void trap_v2_init(struct trap_v2 *trap, const uint32_t *notification, size_t len,
			 const struct snmp_varbind *bindings, size_t count, uint32_t ticks)
{
	*trap = (struct trap_v2){
		.uptime = {.type = SNMP_TYPE_TIMETICKS, .u32 = ticks},
		.trap_oid = {.type = SNMP_TYPE_OID, .oid = {notification, len}},
		.bindings = bindings,
		.count = count,
	};

	trap->list = snmp_varbind_size(sys_uptime_instance, ARRAY_SIZE(sys_uptime_instance),
				       &trap->uptime) +
		     snmp_varbind_size(snmp_trap_oid_instance, ARRAY_SIZE(snmp_trap_oid_instance),
				       &trap->trap_oid) +
		     bindings_size(bindings, count);
	trap->pdu = snmp_ber_sizeof_int32(request_id) + 2U * snmp_ber_sizeof_int32(0) +
		    snmp_ber_sizeof_element(trap->list);
}

/* Write the content of the PDU, whose header the caller wrote. */
static int trap_v2_write(struct snmp_ber_writer *w, const struct trap_v2 *trap)
{
	int ret;

	ret = snmp_ber_write_int32(w, request_id);
	if (ret == 0) {
		ret = snmp_ber_write_int32(w, 0);
	}

	if (ret == 0) {
		ret = snmp_ber_write_int32(w, 0);
	}

	if (ret == 0) {
		ret = snmp_ber_write_header(w, SNMP_BER_TAG_SEQUENCE, trap->list);
	}

	if (ret == 0) {
		ret = snmp_varbind_write(w, sys_uptime_instance, ARRAY_SIZE(sys_uptime_instance),
					 &trap->uptime);
	}

	if (ret == 0) {
		ret = snmp_varbind_write(w, snmp_trap_oid_instance,
					 ARRAY_SIZE(snmp_trap_oid_instance), &trap->trap_oid);
	}

	if (ret == 0) {
		ret = write_bindings(w, trap->bindings, trap->count);
	}

	return ret;
}

static size_t build_v2c(struct snmp_ber_writer *w, const struct snmp_notification_target *t,
			const char *community, const uint32_t *notification, size_t len,
			const struct snmp_varbind *bindings, size_t count, uint32_t ticks)
{
	struct trap_v2 trap;
	size_t total;

	trap_v2_init(&trap, notification, len, bindings, count, ticks);

	total = write_message(w, t, community, SNMP_BER_TAG_TRAP_V2, trap.pdu);
	if (total == 0U) {
		return 0U;
	}

	return (trap_v2_write(w, &trap) == 0) ? total : 0U;
}

/* RFC 3584 section 3.2, steps 1, 3 and 4. The bindings must be valid. */
static void translate_v1(const uint32_t *notification, size_t len,
			 const struct snmp_varbind *bindings, size_t count,
			 const uint32_t **enterprise, size_t *enterprise_len, int32_t *generic,
			 uint32_t *specific)
{
	/* snmpTraps of RFC 3418: the standard notifications and the version 1
	 * enterprise of their translations.
	 */
	static const uint32_t snmp_traps[] = {1, 3, 6, 1, 6, 3, 1, 1, 5};
	static const uint32_t snmp_trap_enterprise_instance[] = {1, 3, 6, 1, 6, 3, 1, 1, 4, 3, 0};

	if (len == ARRAY_SIZE(snmp_traps) + 1U &&
	    snmp_oid_has_prefix(notification, len, snmp_traps, ARRAY_SIZE(snmp_traps)) &&
	    notification[len - 1U] >= 1U && notification[len - 1U] <= STANDARD_TRAP_COUNT) {
		*enterprise = snmp_traps;
		*enterprise_len = ARRAY_SIZE(snmp_traps);
		*generic = (int32_t)notification[len - 1U] - 1;
		*specific = 0U;

		/* A standard trap names its enterprise in snmpTrapEnterprise.0. */
		for (size_t i = 0U; i < count; i++) {
			const struct snmp_varbind *vb = &bindings[i];

			if (vb->value.type == SNMP_TYPE_OID &&
			    snmp_oid_cmp(vb->oid, vb->oid_len, snmp_trap_enterprise_instance,
					 ARRAY_SIZE(snmp_trap_enterprise_instance)) == 0) {
				*enterprise = vb->value.oid.arcs;
				*enterprise_len = vb->value.oid.len;
				break;
			}
		}

		return;
	}

	*enterprise = notification;
	*enterprise_len = (notification[len - 2U] == 0U) ? len - 2U : len - 1U;
	*generic = GENERIC_ENTERPRISE_SPECIFIC;
	/* A sub-identifier has the whole unsigned range, so specific-trap is
	 * an INTEGER that can take more than 32 bits as a signed one.
	 */
	*specific = notification[len - 1U];
}

static size_t build_v1(struct snmp_ber_writer *w, const struct snmp_notification_target *t,
		       const char *community, const uint32_t *notification, size_t len,
		       const struct snmp_varbind *bindings, size_t count, uint32_t ticks)
{
	const uint32_t *enterprise;
	size_t enterprise_len;
	int32_t generic;
	uint32_t specific;
	uint8_t agent_addr[4] = {0};
	size_t list = bindings_size(bindings, count);
	size_t pdu, total;
	int ret;

	translate_v1(notification, len, bindings, count, &enterprise, &enterprise_len, &generic,
		     &specific);

	/* RFC 3584 section 3.2 step 2: the agent's IP address, which only an
	 * IPv4 receiver can be told about.
	 */
	if (IS_ENABLED(CONFIG_NET_IPV4) && t->addr->sa_family == NET_AF_INET) {
		const struct net_in_addr *src =
			net_if_ipv4_select_src_addr(NULL, &net_sin(t->addr)->sin_addr);

		if (src != NULL) {
			memcpy(agent_addr, src, sizeof(agent_addr));
		}
	}

	pdu = snmp_ber_sizeof_oid(enterprise, enterprise_len) +
	      snmp_ber_sizeof_octets(sizeof(agent_addr)) + snmp_ber_sizeof_int32(generic) +
	      snmp_ber_sizeof_uint32(specific) + snmp_ber_sizeof_uint32(ticks) +
	      snmp_ber_sizeof_element(list);

	total = write_message(w, t, community, SNMP_BER_TAG_TRAP_V1, pdu);
	if (total == 0U) {
		return 0U;
	}

	ret = snmp_ber_write_oid(w, enterprise, enterprise_len);
	if (ret == 0) {
		ret = snmp_ber_write_octets(w, SNMP_BER_TAG_IPADDRESS, agent_addr,
					    sizeof(agent_addr));
	}

	if (ret == 0) {
		ret = snmp_ber_write_int32(w, generic);
	}

	if (ret == 0) {
		ret = snmp_ber_write_uint32(w, SNMP_BER_TAG_INTEGER, specific);
	}

	if (ret == 0) {
		ret = snmp_ber_write_uint32(w, SNMP_BER_TAG_TIMETICKS, ticks);
	}

	if (ret == 0) {
		ret = snmp_ber_write_header(w, SNMP_BER_TAG_SEQUENCE, list);
	}

	if (ret == 0) {
		ret = write_bindings(w, bindings, count);
	}

	return (ret == 0) ? total : 0U;
}

/*
 * Reject what no receiver could be sent, so that a message the builders
 * cannot produce afterwards can only be one that does not fit.
 */
static int validate_notification(const uint32_t *notification, size_t len,
				 const struct snmp_varbind *bindings, size_t count)
{
	const uint32_t *enterprise;
	size_t enterprise_len;
	int32_t generic;
	uint32_t specific;

	if (notification == NULL || len < 2U || (bindings == NULL && count > 0U)) {
		return -EINVAL;
	}

	if (snmp_ber_sizeof_oid(notification, len) == 0U) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < count; i++) {
		if (bindings[i].oid == NULL ||
		    snmp_varbind_size(bindings[i].oid, bindings[i].oid_len, &bindings[i].value) ==
			    0U) {
			return -EINVAL;
		}
	}

	/* A version 1 enterprise is an object identifier of its own. */
	translate_v1(notification, len, bindings, count, &enterprise, &enterprise_len, &generic,
		     &specific);
	if (enterprise_len < 2U) {
		return -EINVAL;
	}

	return 0;
}

/* Whether the notify view of a receiver's principal contains the notification
 * and the name of every binding of the application, RFC 3413 section 3.3
 * without sysUpTime.0 and snmpTrapOID.0.
 */
static bool in_notify_view(const struct snmp_vacm_config *policy,
			   const struct snmp_principal *principal, const uint32_t *notification,
			   size_t len, const struct snmp_varbind *bindings, size_t count)
{
	const struct snmp_view *view;

	if (!snmp_access_view(policy, principal, SNMP_VIEW_NOTIFY, &view) ||
	    !snmp_view_contains(view, notification, len)) {
		return false;
	}

	for (size_t i = 0U; i < count; i++) {
		if (!snmp_view_contains(view, bindings[i].oid, bindings[i].oid_len)) {
			return false;
		}
	}

	return true;
}

int snmp_agent_notify(const uint32_t *notification, size_t len, const struct snmp_varbind *bindings,
		      size_t count)
{
	/* Static: used with notify_lock held */
	static uint8_t msg_buf[CONFIG_SNMP_MAX_MSG_SIZE];
	uint32_t ticks = uptime_ticks();
	struct snmp_access access;
	bool counter64;
	int ret;

	ret = validate_notification(notification, len, bindings, count);
	if (ret != 0) {
		return ret;
	}

	/* RFC 3584 section 3.2 step 6: not expressible in version 1. */
	counter64 = bindings_have_counter64(bindings, count);

	(void)k_mutex_lock(&notify_lock, K_FOREVER);

	/* The community table and the policy stay the same for every receiver,
	 * and whoever replaces one of them waits in snmp_notify_wait().
	 */
	snmp_access_get(&access);

	for (size_t i = 0U; i < target_count; i++) {
		const struct snmp_notification_target *t = &target_table[i];
		const struct snmp_principal principal = {
			.security_model = (t->version == SNMP_VERSION_V1) ? SNMP_SECURITY_MODEL_V1
									  : SNMP_SECURITY_MODEL_V2C,
			.security_name = t->security_name,
		};
		const char *community;
		struct snmp_ber_writer w;
		size_t total;
		int err;

		if (t->version == SNMP_VERSION_V1 && counter64) {
			LOG_DBG("Counter64 binding, skipping version 1 receiver");
			continue;
		}

		community = snmp_community_for_notification(&access, t->security_name, t->addr);
		if (community == NULL) {
			LOG_WRN("No community for security name %s, skipping receiver",
				t->security_name);
			continue;
		}

		if (!in_notify_view(access.policy, &principal, notification, len, bindings,
				    count)) {
			LOG_DBG("Not in the notify view of %s, skipping receiver",
				t->security_name);
			continue;
		}

		snmp_ber_writer_init(&w, msg_buf, sizeof(msg_buf));
		if (t->version == SNMP_VERSION_V1) {
			total = build_v1(&w, t, community, notification, len, bindings, count,
					 ticks);
		} else {
			total = build_v2c(&w, t, community, notification, len, bindings, count,
					  ticks);
		}

		if (total == 0U) {
			LOG_WRN("Notification does not fit the message buffer");
			err = -EMSGSIZE;
		} else {
			err = snmp_transport_send(t->addr, family_addrlen(t->addr->sa_family),
						  msg_buf, total);
		}

		if (err != 0 && ret == 0) {
			ret = err;
		}
	}

	request_id = (request_id == INT32_MAX) ? 0 : request_id + 1;
	(void)k_mutex_unlock(&notify_lock);

	return ret;
}

void snmp_notify_wait(void)
{
	(void)k_mutex_lock(&notify_lock, K_FOREVER);
	(void)k_mutex_unlock(&notify_lock);
}

void snmp_notify_cold_start(void)
{
	static const uint32_t cold_start[] = {SNMP_TRAP_COLD_START};
	int ret = snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0U);

	if (ret != 0) {
		LOG_DBG("coldStart not sent (%d)", ret);
	}
}

void snmp_notify_authentication_failure(void)
{
	static const uint32_t authentication_failure[] = {SNMP_TRAP_AUTHENTICATION_FAILURE};
	bool enabled;
	int ret;

	/* Not sent either while the object cannot be read. */
	if (snmp_mib2_snmp_authen_traps_get(&enabled) != 0 || !enabled) {
		return;
	}

	ret = snmp_agent_notify(authentication_failure, ARRAY_SIZE(authentication_failure), NULL,
				0U);
	if (ret != 0) {
		LOG_DBG("authenticationFailure not sent (%d)", ret);
	}
}
