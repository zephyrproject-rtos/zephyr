/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(snmp_sample, LOG_LEVEL_INF);

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/snmp.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

/* The sample's objects live below its product identifier in the subtree of
 * CONFIG_SNMP_ENTERPRISE_NUMBER. The sample uses 32473, which RFC 5612
 * reserves for documentation; an application uses the enterprise number IANA
 * assigned to its vendor.
 */
#define SAMPLE_ENTERPRISE    1, 3, 6, 1, 4, 1, CONFIG_SNMP_ENTERPRISE_NUMBER
#define SAMPLE_BASE          SAMPLE_ENTERPRISE, 1
#define SAMPLE_NOTIFICATIONS SAMPLE_BASE, 0
#define SAMPLE_OBJECTS       SAMPLE_BASE, 1
#define SAMPLE_CAPABILITIES  SAMPLE_BASE, 2

#define LEVEL_MIN 0
#define LEVEL_MAX 100

static int32_t level = 50;

/* sampleUpTime: seconds since boot, a read-only Counter32 */
static int uptime_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	val->u32 = (uint32_t)(k_uptime_get() / MSEC_PER_SEC);

	return 0;
}

/* sampleLevel: a writable INTEGER in the range 0..100 */
static int level_get(const struct snmp_object *obj, void *row, struct snmp_value *val)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	val->i32 = level;

	return 0;
}

static int level_set(const struct snmp_object *obj, void *row, const struct snmp_value *val,
		     enum snmp_set_phase phase)
{
	/* sampleLevelChanged, sent when a manager changes sampleLevel, carries
	 * the new value of sampleLevel.0 as its OBJECTS clause says.
	 */
	static const uint32_t level_changed[] = {SAMPLE_NOTIFICATIONS, 1};
	static const uint32_t level_instance[] = {SAMPLE_OBJECTS, 2, 0};
	const struct snmp_varbind bindings[] = {
		{.oid = level_instance,
		 .oid_len = ARRAY_SIZE(level_instance),
		 .value = {.type = SNMP_TYPE_INTEGER, .i32 = val->i32}},
	};
	int ret;

	ARG_UNUSED(obj);
	ARG_UNUSED(row);

	/* The check phase validates; nothing may change here. */
	if (val->i32 < LEVEL_MIN || val->i32 > LEVEL_MAX) {
		return -ERANGE;
	}

	if (phase == SNMP_SET_CHECK) {
		return 0;
	}

	level = val->i32;
	LOG_INF("sampleLevel set to %d", level);

	/* Tell the receivers; failing to reach them does not fail the SET. */
	ret = snmp_agent_notify(level_changed, ARRAY_SIZE(level_changed), bindings,
				ARRAY_SIZE(bindings));
	if (ret != 0) {
		LOG_WRN("sampleLevelChanged not sent (%d)", ret);
	}

	return 0;
}

SNMP_SCALAR_DEFINE(sample_uptime, SNMP_TYPE_COUNTER32, uptime_get, NULL, NULL, SAMPLE_OBJECTS, 1);
SNMP_SCALAR_DEFINE(sample_level, SNMP_TYPE_INTEGER, level_get, level_set, NULL, SAMPLE_OBJECTS, 2);

/* Listed in sysORTable next to the library's own entry */
SNMP_CAPABILITY_DEFINE(sample_capabilities, "Objects of the Zephyr SNMP agent sample",
		       SAMPLE_CAPABILITIES, 1);

/* Security name of the notification receiver */
#define SAMPLE_RECEIVER "receiver"

static struct snmp_notification_target target = {
	.version = IS_ENABLED(CONFIG_SAMPLE_SNMP_TRAP_V1) ? SNMP_VERSION_V1 : SNMP_VERSION_V2C,
	.security_name = SAMPLE_RECEIVER,
};

static int set_notification_receiver(void)
{
	static struct net_sockaddr_in addr4 = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(SNMP_TRAP_PORT),
	};
	static struct net_sockaddr_in6 addr6 = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(SNMP_TRAP_PORT),
	};
	const char *host = CONFIG_SAMPLE_SNMP_TRAP_RECEIVER;

	/* A receiver without a community string would get no notification */
	if (host[0] == '\0' || CONFIG_SAMPLE_SNMP_TRAP_COMMUNITY[0] == '\0') {
		return 0;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) &&
	    zsock_inet_pton(NET_AF_INET, host, &addr4.sin_addr) == 1) {
		target.addr = (struct net_sockaddr *)&addr4;
		target.addrlen = sizeof(addr4);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
		   zsock_inet_pton(NET_AF_INET6, host, &addr6.sin6_addr) == 1) {
		target.addr = (struct net_sockaddr *)&addr6;
		target.addrlen = sizeof(addr6);
	} else {
		LOG_ERR("Cannot parse notification receiver %s", host);
		return -EINVAL;
	}

	return snmp_agent_set_notification_targets(&target, 1);
}

/* Start the agent. Its engine identifier is derived from the enterprise
 * number and the device identifier of hwinfo; on a board whose hwinfo driver
 * has none, the sample assigns one of its own.
 */
static int start_agent(void)
{
	static const char text[] = "snmp-agent-sample";
	uint8_t engine_id[5 + sizeof(text) - 1];
	int ret;

	ret = snmp_agent_start();
	if (ret != -ENODATA) {
		return ret;
	}

	LOG_INF("No device ID, assigning the engine ID");

	/* The SnmpEngineID format of RFC 3411: four octets with the enterprise
	 * number in network byte order and its first bit set, which marks this
	 * format, then the format octet, 4 for administratively assigned text,
	 * and the text without its NUL terminator.
	 */
	sys_put_be32(0x80000000U | (uint32_t)CONFIG_SNMP_ENTERPRISE_NUMBER, engine_id);
	engine_id[4] = 4;
	memcpy(&engine_id[5], text, sizeof(text) - 1);

	ret = snmp_agent_set_engine_id(engine_id, sizeof(engine_id));
	if (ret != 0) {
		return ret;
	}

	return snmp_agent_start();
}

/*
 * With CONFIG_SNMP_VACM: the read community sees the system group without
 * sysContact and the sample's objects, the write community sees everything
 * but may set sampleLevel only, and the receiver gets the standard
 * notifications and those of the sample.
 */
static const uint32_t internet[] = {1, 3, 6, 1};
static const uint32_t system_group[] = {1, 3, 6, 1, 2, 1, 1};
static const uint32_t sys_contact[] = {1, 3, 6, 1, 2, 1, 1, 4};
static const uint32_t snmp_traps[] = {1, 3, 6, 1, 6, 3, 1, 1, 5};
static const uint32_t sample[] = {SAMPLE_BASE};
static const uint32_t level_object[] = {SAMPLE_OBJECTS, 2};
static const struct snmp_view_family monitor[] = {
	{.subtree = system_group, .subtree_len = ARRAY_SIZE(system_group)},
	{.subtree = sys_contact, .subtree_len = ARRAY_SIZE(sys_contact), .excluded = true},
	{.subtree = sample, .subtree_len = ARRAY_SIZE(sample)},
};
static const struct snmp_view_family all[] = {
	{.subtree = internet, .subtree_len = ARRAY_SIZE(internet)},
};
static const struct snmp_view_family level_only[] = {
	{.subtree = level_object, .subtree_len = ARRAY_SIZE(level_object)},
};
static const struct snmp_view_family notifications[] = {
	{.subtree = snmp_traps, .subtree_len = ARRAY_SIZE(snmp_traps)},
	{.subtree = sample, .subtree_len = ARRAY_SIZE(sample)},
};
static const struct snmp_view views[] = {
	{"monitor", monitor, ARRAY_SIZE(monitor)},
	{"all", all, ARRAY_SIZE(all)},
	{"level", level_only, ARRAY_SIZE(level_only)},
	{"notifications", notifications, ARRAY_SIZE(notifications)},
};
static const struct snmp_vacm_group groups[] = {
	{"monitoring", SNMP_SECURITY_MODEL_V1, SNMP_SECURITY_NAME_READ},
	{"monitoring", SNMP_SECURITY_MODEL_V2C, SNMP_SECURITY_NAME_READ},
	{"operators", SNMP_SECURITY_MODEL_V1, SNMP_SECURITY_NAME_WRITE},
	{"operators", SNMP_SECURITY_MODEL_V2C, SNMP_SECURITY_NAME_WRITE},
	{"receivers", SNMP_SECURITY_MODEL_V1, SAMPLE_RECEIVER},
	{"receivers", SNMP_SECURITY_MODEL_V2C, SAMPLE_RECEIVER},
};
static const struct snmp_vacm_access access[] = {
	{.group_name = "monitoring", .read_view = "monitor"},
	{.group_name = "operators", .read_view = "all", .write_view = "level"},
	{.group_name = "receivers", .notify_view = "notifications"},
};
static const struct snmp_vacm_config policy = {
	.groups = groups,
	.group_count = ARRAY_SIZE(groups),
	.access = access,
	.access_count = ARRAY_SIZE(access),
	.views = views,
	.view_count = ARRAY_SIZE(views),
};

int main(void)
{
	/* Reported as sysObjectID */
	static const uint32_t sample_object_id[] = {SAMPLE_BASE};
	static const struct snmp_community communities[] = {
		{
			.name = CONFIG_SAMPLE_SNMP_WRITE_COMMUNITY,
			.security_name = SNMP_SECURITY_NAME_WRITE,
		},
		{
			.name = CONFIG_SAMPLE_SNMP_READ_COMMUNITY,
			.security_name = SNMP_SECURITY_NAME_READ,
		},
		/* The community of the notifications, which no request may use */
		{
			.name = CONFIG_SAMPLE_SNMP_TRAP_COMMUNITY,
			.security_name = SAMPLE_RECEIVER,
			.notify_only = true,
		},
	};
	int ret;

	ret = snmp_agent_set_communities(communities, ARRAY_SIZE(communities));
	if (ret != 0) {
		LOG_ERR("Cannot set communities (%d)", ret);
		return 0;
	}

	if (IS_ENABLED(CONFIG_SNMP_VACM)) {
		ret = snmp_agent_set_vacm(&policy);
		if (ret != 0) {
			LOG_ERR("Cannot set the access policy (%d)", ret);
			return 0;
		}
	}

	ret = snmp_mib2_system_set_object_id(sample_object_id, ARRAY_SIZE(sample_object_id));
	if (ret != 0) {
		LOG_ERR("Cannot set sysObjectID (%d)", ret);
		return 0;
	}

	/* Receivers set before the start get the coldStart notification. */
	ret = set_notification_receiver();
	if (ret != 0) {
		LOG_ERR("Cannot set notification receiver (%d)", ret);
		return 0;
	}

	ret = start_agent();
	if (ret != 0) {
		LOG_ERR("Cannot start the SNMP agent (%d)", ret);
		return 0;
	}

	LOG_INF("SNMP agent listening on UDP port %d", CONFIG_SNMP_PORT);

	/* The agent answers from the socket service thread; main is done. */
	return 0;
}
