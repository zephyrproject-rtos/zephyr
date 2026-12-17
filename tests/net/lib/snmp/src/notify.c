/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/net/snmp.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "helpers.h"
#include "test_objects.h"

/* Two receivers on loopback, one per protocol version */
#define RECEIVER_V2C_PORT  16162
#define RECEIVER_V1_PORT   16163
#define RECEIVE_TIMEOUT_MS 500

#define OID_LEN_OF(arr) ARRAY_SIZE(arr)

static const uint32_t snmp_traps[] = {1, 3, 6, 1, 6, 3, 1, 1, 5};

static const uint32_t cold_start[] = {1, 3, 6, 1, 6, 3, 1, 1, 5, 1};

static int receiver_v2c = -1;
static int receiver_v1 = -1;

/* Decoded fields of a received trap of either version */
struct trap {
	int32_t version;
	char community[32];
	uint8_t pdu_tag;
	/* SNMPv2-Trap */
	uint32_t uptime;
	uint32_t oid[CONFIG_SNMP_OID_MAX_LEN];
	size_t oid_len;
	/* Trap-PDU */
	uint32_t enterprise[CONFIG_SNMP_OID_MAX_LEN];
	size_t enterprise_len;
	uint8_t agent_addr[4];
	int32_t generic;
	uint32_t specific;
	size_t binding_count;
	/* First binding after the standard ones of an SNMPv2-Trap */
	uint32_t vb_oid[CONFIG_SNMP_OID_MAX_LEN];
	size_t vb_oid_len;
	uint8_t vb_tag;
	int32_t vb_i32;
};

static int open_receiver(uint16_t port)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(port),
	};
	int sock;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &addr.sin_addr), 1);
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create receiver (%d)", -errno);
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "Cannot bind receiver (%d)", -errno);

	return sock;
}

/* The receivers of a test on loopback, which the agent uses in place */
static struct snmp_notification_target targets[2];
static size_t target_count;

/* Set a table of one receiver; returns what
 * snmp_agent_set_notification_targets() does. The address must stay while
 * the table is set.
 */
static int set_target(const struct net_sockaddr *addr, net_socklen_t addrlen,
		      enum snmp_version version, const char *security_name)
{
	/* Two, so that the table that is set stays as it is */
	static struct snmp_notification_target tables[2];
	static size_t set;
	struct snmp_notification_target *target = &tables[1U - set];
	int ret;

	*target = (struct snmp_notification_target){
		.addr = addr,
		.addrlen = addrlen,
		.version = version,
		.security_name = security_name,
	};

	ret = snmp_agent_set_notification_targets(target, 1);
	if (ret == 0) {
		set = 1U - set;
	}

	return ret;
}

/* Add a receiver on loopback to the table of the test and set it again. */
static void add_target(uint16_t port, enum snmp_version version, const char *security_name)
{
	static struct net_sockaddr_in target_addrs[ARRAY_SIZE(targets)];
	struct net_sockaddr_in *addr = &target_addrs[target_count];

	zassert_true(target_count < ARRAY_SIZE(targets));
	*addr = (struct net_sockaddr_in){
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(port),
	};
	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &addr->sin_addr), 1);
	targets[target_count] = (struct snmp_notification_target){
		.addr = (struct net_sockaddr *)addr,
		.addrlen = sizeof(*addr),
		.version = version,
		.security_name = security_name,
	};
	target_count++;

	zassert_ok(snmp_agent_set_notification_targets(targets, target_count));
}

/* Wait for one datagram; returns its length or -1 on timeout. */
static int receive(int sock, uint8_t *buf, size_t size)
{
	struct zsock_pollfd fds[] = {{.fd = sock, .events = ZSOCK_POLLIN}};
	int ret;

	ret = zsock_poll(fds, 1, RECEIVE_TIMEOUT_MS);
	if (ret <= 0) {
		return -1;
	}

	ret = zsock_recv(sock, buf, size, 0);
	zassert_true(ret >= 0, "Receiving failed (%d)", -errno);

	return ret;
}

/* Decode the name and, for an INTEGER, the value of the first application
 * binding; count the rest.
 */
static void decode_bindings(struct snmp_ber_reader *list, struct trap *t)
{
	if (!snmp_ber_reader_at_end(list)) {
		struct snmp_ber_reader vb;

		zassert_ok(snmp_ber_read_sequence(list, SNMP_BER_TAG_SEQUENCE, &vb));
		zassert_ok(
			snmp_ber_read_oid(&vb, t->vb_oid, ARRAY_SIZE(t->vb_oid), &t->vb_oid_len));
		zassert_ok(snmp_ber_peek_tag(&vb, &t->vb_tag));
		if (t->vb_tag == SNMP_BER_TAG_INTEGER) {
			zassert_ok(snmp_ber_read_int32(&vb, &t->vb_i32));
		} else {
			zassert_ok(snmp_ber_skip(&vb));
		}
		zassert_true(snmp_ber_reader_at_end(&vb), "Trailing bytes in binding");
		t->binding_count++;
	}

	while (!snmp_ber_reader_at_end(list)) {
		zassert_ok(snmp_ber_skip(list));
		t->binding_count++;
	}
}

static void decode_trap(const uint8_t *data, size_t len, struct trap *t)
{
	struct snmp_ber_reader outer, msg, pdu, list, vb;
	const uint8_t *octets;
	size_t octets_len, pdu_len;

	memset(t, 0, sizeof(*t));

	snmp_ber_reader_init(&outer, data, len);
	zassert_ok(snmp_ber_read_sequence(&outer, SNMP_BER_TAG_SEQUENCE, &msg));
	zassert_true(snmp_ber_reader_at_end(&outer));
	zassert_ok(snmp_ber_read_int32(&msg, &t->version));
	zassert_ok(snmp_ber_read_octets(&msg, SNMP_BER_TAG_OCTET_STRING, &octets, &octets_len));
	zassert_true(octets_len < sizeof(t->community));
	memcpy(t->community, octets, octets_len);
	zassert_ok(snmp_ber_read_header(&msg, &t->pdu_tag, &pdu_len));
	snmp_ber_reader_init(&pdu, &msg.data[msg.pos], pdu_len);

	if (t->pdu_tag == SNMP_BER_TAG_TRAP_V2) {
		static const uint32_t sys_uptime_inst[] = {1, 3, 6, 1, 2, 1, 1, 3, 0};
		static const uint32_t snmp_trap_oid_inst[] = {1, 3, 6, 1, 6, 3, 1, 1, 4, 1, 0};
		int32_t i32;
		uint32_t name[CONFIG_SNMP_OID_MAX_LEN];
		size_t name_len;

		zassert_ok(snmp_ber_read_int32(&pdu, &i32), "request-id");
		zassert_ok(snmp_ber_read_int32(&pdu, &i32));
		zassert_equal(i32, 0, "error-status");
		zassert_ok(snmp_ber_read_int32(&pdu, &i32));
		zassert_equal(i32, 0, "error-index");
		zassert_ok(snmp_ber_read_sequence(&pdu, SNMP_BER_TAG_SEQUENCE, &list));

		zassert_ok(snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb));
		zassert_ok(snmp_ber_read_oid(&vb, name, ARRAY_SIZE(name), &name_len));
		zassert_equal(
			snmp_oid_cmp(name, name_len, sys_uptime_inst, ARRAY_SIZE(sys_uptime_inst)),
			0, "First binding is not sysUpTime.0");
		zassert_ok(snmp_ber_read_uint32(&vb, SNMP_BER_TAG_TIMETICKS, &t->uptime));

		zassert_ok(snmp_ber_read_sequence(&list, SNMP_BER_TAG_SEQUENCE, &vb));
		zassert_ok(snmp_ber_read_oid(&vb, name, ARRAY_SIZE(name), &name_len));
		zassert_equal(snmp_oid_cmp(name, name_len, snmp_trap_oid_inst,
					   ARRAY_SIZE(snmp_trap_oid_inst)),
			      0, "Second binding is not snmpTrapOID.0");
		zassert_ok(snmp_ber_read_oid(&vb, t->oid, ARRAY_SIZE(t->oid), &t->oid_len));
		t->binding_count = 2;
		decode_bindings(&list, t);
	} else if (t->pdu_tag == SNMP_BER_TAG_TRAP_V1) {
		zassert_ok(snmp_ber_read_oid(&pdu, t->enterprise, ARRAY_SIZE(t->enterprise),
					     &t->enterprise_len));
		zassert_ok(
			snmp_ber_read_octets(&pdu, SNMP_BER_TAG_IPADDRESS, &octets, &octets_len));
		zassert_equal(octets_len, 4);
		memcpy(t->agent_addr, octets, 4);
		zassert_ok(snmp_ber_read_int32(&pdu, &t->generic));
		zassert_ok(snmp_ber_read_uint32(&pdu, SNMP_BER_TAG_INTEGER, &t->specific));
		zassert_ok(snmp_ber_read_uint32(&pdu, SNMP_BER_TAG_TIMETICKS, &t->uptime));
		zassert_ok(snmp_ber_read_sequence(&pdu, SNMP_BER_TAG_SEQUENCE, &list));
		decode_bindings(&list, t);
	} else {
		zassert_unreachable("PDU tag 0x%02x", t->pdu_tag);
	}

	zassert_true(snmp_ber_reader_at_end(&pdu), "Trailing bytes in PDU");
}

static void expect_trap(int sock, struct trap *t)
{
	uint8_t buf[256];
	int len = receive(sock, buf, sizeof(buf));

	zassert_true(len > 0, "No notification received");
	decode_trap(buf, (size_t)len, t);
}

static void expect_silence(int sock)
{
	uint8_t buf[256];

	zassert_equal(receive(sock, buf, sizeof(buf)), -1, "Unexpected notification");
}

/* bindings counts the application's, after sysUpTime.0 and snmpTrapOID.0 */
static void expect_v2c(const struct trap *t, const uint32_t *oid, size_t len, size_t bindings)
{
	zassert_equal(t->version, SNMP_VERSION_V2C);
	zassert_equal(t->pdu_tag, SNMP_BER_TAG_TRAP_V2);
	zassert_str_equal(t->community, "trapv2");
	zassert_equal(snmp_oid_cmp(t->oid, t->oid_len, oid, len), 0, "Wrong snmpTrapOID");
	zassert_equal(t->binding_count, 2 + bindings);
	zassert_true(t->uptime < 100, "sysUpTime %u", t->uptime);
}

static void expect_v1(const struct trap *t, const uint32_t *enterprise, size_t enterprise_len,
		      int32_t generic, uint32_t specific, size_t bindings)
{
	static const uint8_t loopback[4] = {127, 0, 0, 1};

	zassert_equal(t->version, SNMP_VERSION_V1);
	zassert_equal(t->pdu_tag, SNMP_BER_TAG_TRAP_V1);
	zassert_str_equal(t->community, "trapv1");
	zassert_equal(snmp_oid_cmp(t->enterprise, t->enterprise_len, enterprise, enterprise_len), 0,
		      "Wrong enterprise");
	zassert_mem_equal(t->agent_addr, loopback, 4, "agent-addr");
	zassert_equal(t->generic, generic, "generic-trap %d", t->generic);
	zassert_equal(t->specific, specific, "specific-trap %u", t->specific);
	zassert_equal(t->binding_count, bindings);
	zassert_true(t->uptime < 100, "time-stamp %u", t->uptime);
}

static void expect_int32_binding(const struct trap *t, const uint32_t *oid, size_t len,
				 int32_t value)
{
	zassert_equal(snmp_oid_cmp(t->vb_oid, t->vb_oid_len, oid, len), 0, "Wrong binding name");
	zassert_equal(t->vb_tag, SNMP_BER_TAG_INTEGER, "Binding tag 0x%02x", t->vb_tag);
	zassert_equal(t->vb_i32, value, "Binding value %d", t->vb_i32);
}

/* Send a request to the running agent through the network. */
static void send_bindings(int32_t version, const char *community, const struct req_vb *vbs,
			  size_t count)
{
	struct net_sockaddr_in agent = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_SNMP_PORT),
	};
	size_t start, len;
	int sock;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &agent.sin_addr), 1);
	len = build_request(version, community, SNMP_BER_TAG_GET_REQUEST, 0, 0, vbs, count, &start);
	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0);
	zassert_equal(zsock_sendto(sock, &req_buf[start], len, 0, (struct net_sockaddr *)&agent,
				   sizeof(agent)),
		      (int)len);
	(void)zsock_close(sock);
}

static void send_request(int32_t version, const char *community)
{
	const struct req_vb vbs[] = {VB_NULL(TEST_OID_A, 0)};

	send_bindings(version, community, vbs, ARRAY_SIZE(vbs));
}

static void *suite_setup(void)
{
	receiver_v2c = open_receiver(RECEIVER_V2C_PORT);
	receiver_v1 = open_receiver(RECEIVER_V1_PORT);

	return NULL;
}

static void suite_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(snmp_agent_set_notification_targets(NULL, 0));
	(void)zsock_close(receiver_v2c);
	(void)zsock_close(receiver_v1);
}

static void before(void *fixture)
{
	/* The communities of the receivers, named after them, are for
	 * notifications only. The request communities are those of Kconfig.
	 */
	static const struct snmp_community communities[] = {
		{.name = CONFIG_SNMP_COMMUNITY_WRITE, .security_name = SNMP_SECURITY_NAME_WRITE},
		{.name = CONFIG_SNMP_COMMUNITY_READ, .security_name = SNMP_SECURITY_NAME_READ},
		{.name = "trapv2", .security_name = "trapv2", .notify_only = true},
		{.name = "trapv1", .security_name = "trapv1", .notify_only = true},
	};

	ARG_UNUSED(fixture);

	zassert_ok(snmp_agent_set_communities(communities, ARRAY_SIZE(communities)));
	if (IS_ENABLED(CONFIG_SNMP_VACM)) {
		zassert_ok(snmp_agent_set_vacm(NULL));
	}
	snmp_mib2_snmp_set_authen_traps(true);
	zassert_ok(snmp_agent_set_notification_targets(NULL, 0));
	target_count = 0;
}

/* Leave nothing that a failed test did not read to the next one */
static void drain(int sock)
{
	uint8_t buf[1];

	while (zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT) >= 0) {
		/* Discarded */
	}
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)snmp_agent_stop();
	/* A failed test leaves no policy to the suites that reset none */
	(void)snmp_agent_set_vacm(NULL);
	drain(receiver_v2c);
	drain(receiver_v1);
}

ZTEST(snmp_notify, test_targets)
{
	struct net_sockaddr_in addr = {.sin_family = NET_AF_INET};
	struct net_sockaddr_in bad = {.sin_family = NET_AF_UNSPEC};
	char too_long[SNMP_SECURITY_NAME_MAX_LEN + 2];
	struct snmp_notification_target two[] = {
		{
			.addr = (struct net_sockaddr *)&addr,
			.addrlen = sizeof(addr),
			.version = SNMP_VERSION_V2C,
			.security_name = "trapv2",
		},
		{
			.addr = (struct net_sockaddr *)&addr,
			.addrlen = sizeof(addr),
			.version = (enum snmp_version)3,
			.security_name = "trapv2",
		},
	};

	memset(too_long, 'c', sizeof(too_long) - 1);
	too_long[sizeof(too_long) - 1] = '\0';

	zassert_equal(snmp_agent_set_notification_targets(NULL, 1), -EINVAL);
	zassert_equal(set_target(NULL, sizeof(addr), SNMP_VERSION_V2C, "x"), -EINVAL);
	zassert_equal(
		set_target((struct net_sockaddr *)&addr, sizeof(addr), SNMP_VERSION_V2C, NULL),
		-EINVAL);
	zassert_equal(set_target((struct net_sockaddr *)&bad, sizeof(bad), SNMP_VERSION_V2C, "x"),
		      -EINVAL);
	zassert_equal(
		set_target((struct net_sockaddr *)&addr, sizeof(addr), (enum snmp_version)3, "x"),
		-EINVAL);
	zassert_equal(
		set_target((struct net_sockaddr *)&addr, sizeof(addr), SNMP_VERSION_V2C, too_long),
		-EINVAL);
	zassert_equal(set_target((struct net_sockaddr *)&addr, sizeof(addr), SNMP_VERSION_V2C, ""),
		      -EINVAL);
	too_long[SNMP_SECURITY_NAME_MAX_LEN] = '\0';
	zassert_ok(
		set_target((struct net_sockaddr *)&addr, sizeof(addr), SNMP_VERSION_V2C, too_long));

	/* A table with an invalid receiver is refused as a whole */
	zassert_equal(snmp_agent_set_notification_targets(two, ARRAY_SIZE(two)), -EINVAL);
	zassert_ok(snmp_agent_set_notification_targets(two, 1));

	/* Nothing can be sent while the agent is stopped */
	zassert_equal(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0), -ENOTCONN);
	zassert_equal(snmp_agent_notify(NULL, 2, NULL, 0), -EINVAL);
	zassert_equal(snmp_agent_notify(cold_start, 1, NULL, 0), -EINVAL);

	zassert_ok(snmp_agent_set_notification_targets(NULL, 0));
}

/* What cannot be encoded is refused before any receiver is considered. */
/* A receiver address is complete and of a family the agent is built for. */
ZTEST(snmp_notify, test_target_addresses)
{
	struct net_sockaddr_in addr = {.sin_family = NET_AF_INET};
	struct net_sockaddr_in6 addr6 = {.sin6_family = NET_AF_INET6};

	zassert_equal(set_target((struct net_sockaddr *)&addr, sizeof(addr), SNMP_VERSION_V2C, "x"),
		      IS_ENABLED(CONFIG_NET_IPV4) ? 0 : -EINVAL);
	zassert_equal(
		set_target((struct net_sockaddr *)&addr6, sizeof(addr6), SNMP_VERSION_V2C, "x"),
		IS_ENABLED(CONFIG_NET_IPV6) ? 0 : -EINVAL);

	zassert_equal(
		set_target((struct net_sockaddr *)&addr, sizeof(addr) - 1, SNMP_VERSION_V2C, "x"),
		-EINVAL, "Truncated IPv4 address");
	zassert_equal(
		set_target((struct net_sockaddr *)&addr6, sizeof(addr), SNMP_VERSION_V2C, "x"),
		-EINVAL, "IPv6 address with the size of an IPv4 one");

	zassert_ok(snmp_agent_set_notification_targets(NULL, 0));
}

/* A table of receivers replaces the one before, and is used in place */
ZTEST(snmp_notify, test_replace_targets)
{
	struct trap t;

	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "trapv1");

	/* The second receiver only */
	zassert_ok(snmp_agent_set_notification_targets(&targets[1], 1));
	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v1, &t);
	expect_v1(&t, snmp_traps, ARRAY_SIZE(snmp_traps), 0, 0, 0);
	expect_silence(receiver_v2c);

	zassert_ok(snmp_agent_set_notification_targets(targets, 2));
	zassert_ok(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0));
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, cold_start, ARRAY_SIZE(cold_start), 0);
	expect_trap(receiver_v1, &t);

	zassert_ok(snmp_agent_stop());
}

ZTEST(snmp_notify, test_invalid_notifications)
{
	static const uint32_t bad_first_arc[] = {3, 1, 5};
	static const uint32_t no_enterprise[] = {1, 3};
	const struct snmp_varbind no_name = {
		.oid = NULL, .oid_len = 0, .value = {.type = SNMP_TYPE_INTEGER, .i32 = 1}};
	const struct snmp_varbind bad_name = {.oid = bad_first_arc,
					      .oid_len = ARRAY_SIZE(bad_first_arc),
					      .value = {.type = SNMP_TYPE_INTEGER, .i32 = 1}};
	const struct snmp_varbind bad_value = {.oid = cold_start,
					       .oid_len = ARRAY_SIZE(cold_start),
					       .value = {.type = (enum snmp_type)99}};

	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &(struct trap){0});

	zassert_equal(snmp_agent_notify(bad_first_arc, ARRAY_SIZE(bad_first_arc), NULL, 0),
		      -EINVAL);
	zassert_equal(snmp_agent_notify(no_enterprise, ARRAY_SIZE(no_enterprise), NULL, 0),
		      -EINVAL);
	zassert_equal(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 1), -EINVAL);
	zassert_equal(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), &no_name, 1), -EINVAL);
	zassert_equal(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), &bad_name, 1), -EINVAL);
	zassert_equal(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), &bad_value, 1),
		      -EINVAL);
	expect_silence(receiver_v2c);

	zassert_ok(snmp_agent_stop());
}

ZTEST(snmp_notify, test_cold_start_and_authentication_failure)
{
	static const uint32_t auth_failure[] = {1, 3, 6, 1, 6, 3, 1, 1, 5, 5};
	/* A version 1 request cannot carry a Counter64 */
	const struct req_vb carries[] = {VB_TAG(SNMP_BER_TAG_COUNTER64, TEST_OID_A, 0)};
	struct trap t;

	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "trapv1");

	zassert_ok(snmp_agent_start());

	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, cold_start, ARRAY_SIZE(cold_start), 0);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, snmp_traps, ARRAY_SIZE(snmp_traps), 0, 0, 0);

	/* An unknown community raises authenticationFailure ... */
	send_request(V2C, "wrong");
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, auth_failure, ARRAY_SIZE(auth_failure), 0);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, snmp_traps, ARRAY_SIZE(snmp_traps), 4, 0, 0);

	/* ... as does one for notifications only ... */
	send_request(V2C, "trapv2");
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, auth_failure, ARRAY_SIZE(auth_failure), 0);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, snmp_traps, ARRAY_SIZE(snmp_traps), 4, 0, 0);

	/* ... also when its PDU cannot be decoded, RFC 1157 section 4.1 ... */
	send_bindings(V1, "wrong", carries, ARRAY_SIZE(carries));
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, auth_failure, ARRAY_SIZE(auth_failure), 0);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, snmp_traps, ARRAY_SIZE(snmp_traps), 4, 0, 0);

	/* ... unless snmpEnableAuthenTraps says otherwise ... */
	snmp_mib2_snmp_set_authen_traps(false);
	send_request(V1, "wrong");
	expect_silence(receiver_v2c);
	expect_silence(receiver_v1);

	/* ... and a known community never does */
	snmp_mib2_snmp_set_authen_traps(true);
	send_request(V2C, "public");
	expect_silence(receiver_v2c);

	zassert_ok(snmp_agent_stop());
}

/* RFC 3584 section 5.2.3: the community of a receiver is that of the first
 * entry of its security name with no sources or a source whose address is
 * that of the receiver; section 5.3: the length of a prefix is not used.
 */
ZTEST(snmp_notify, test_receiver_communities)
{
	static const struct snmp_address_prefix elsewhere[] = {
		{.family = NET_AF_INET, .len = 8, .in = {.s4_addr = {10, 0, 0, 0}}},
	};
	static const struct snmp_address_prefix loopback_net[] = {
		{.family = NET_AF_INET, .len = 8, .in = {.s4_addr = {127, 0, 0, 0}}},
	};
	static const struct snmp_address_prefix receiver_host[] = {
		{.family = NET_AF_INET, .len = 8, .in = {.s4_addr = {127, 0, 0, 1}}},
	};
	static const struct snmp_community table[] = {
		{.name = "", .security_name = "receiver"},
		{.name = "far",
		 .security_name = "receiver",
		 .sources = elsewhere,
		 .source_count = ARRAY_SIZE(elsewhere)},
		{.name = "net",
		 .security_name = "receiver",
		 .sources = loopback_net,
		 .source_count = ARRAY_SIZE(loopback_net)},
		{.name = "near",
		 .security_name = "receiver",
		 .sources = receiver_host,
		 .source_count = ARRAY_SIZE(receiver_host)},
		{.name = "later", .security_name = "receiver"},
	};
	struct trap t;

	zassert_ok(snmp_agent_set_communities(table, ARRAY_SIZE(table)));
	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "receiver");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "nobody");

	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &t);
	zassert_str_equal(t.community, "near");

	/* A receiver without a community gets nothing, which is no error */
	expect_silence(receiver_v1);
	zassert_ok(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0));
	expect_trap(receiver_v2c, &t);
	zassert_str_equal(t.community, "near");
	expect_silence(receiver_v1);

	zassert_ok(snmp_agent_stop());
}

/* RFC 3584 section 5.3: a source with a port is the address of a receiver at
 * that port only.
 */
ZTEST(snmp_notify, test_receiver_ports)
{
	static const struct snmp_address_prefix v1_port[] = {
		{.family = NET_AF_INET,
		 .len = 32,
		 .port = RECEIVER_V1_PORT,
		 .in = {.s4_addr = {127, 0, 0, 1}}},
	};
	static const struct snmp_address_prefix v2c_port[] = {
		{.family = NET_AF_INET,
		 .len = 32,
		 .port = RECEIVER_V2C_PORT,
		 .in = {.s4_addr = {127, 0, 0, 1}}},
	};
	static const struct snmp_address_prefix other_port[] = {
		{.family = NET_AF_INET,
		 .len = 32,
		 .port = RECEIVER_V2C_PORT + 2,
		 .in = {.s4_addr = {127, 0, 0, 1}}},
	};
	static const struct snmp_community by_port[] = {
		{.name = "first",
		 .security_name = "receiver",
		 .sources = v1_port,
		 .source_count = ARRAY_SIZE(v1_port)},
		{.name = "second",
		 .security_name = "receiver",
		 .sources = v2c_port,
		 .source_count = ARRAY_SIZE(v2c_port)},
	};
	static const struct snmp_community elsewhere[] = {
		{.name = "other",
		 .security_name = "receiver",
		 .sources = other_port,
		 .source_count = ARRAY_SIZE(other_port)},
	};
	struct trap t;

	zassert_ok(snmp_agent_set_communities(by_port, ARRAY_SIZE(by_port)));
	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "receiver");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "receiver");

	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &t);
	zassert_str_equal(t.community, "second");
	expect_trap(receiver_v1, &t);
	zassert_str_equal(t.community, "first");

	/* No receiver is at the port of the only source */
	zassert_ok(snmp_agent_set_communities(elsewhere, ARRAY_SIZE(elsewhere)));
	zassert_ok(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0));
	expect_silence(receiver_v2c);
	expect_silence(receiver_v1);

	zassert_ok(snmp_agent_stop());
}

/* RFC 3584 section 3.2: enterprise-specific notifications in version 1. */
ZTEST(snmp_notify, test_enterprise_notification)
{
	static const uint32_t with_zero[] = {1, 3, 6, 1, 4, 1, 99999, 0, 7};
	static const uint32_t without_zero[] = {1, 3, 6, 1, 4, 1, 99999, 3};
	static const uint32_t largest[] = {1, 3, 6, 1, 4, 1, 99999, 0, UINT32_MAX};
	static const uint32_t enterprise[] = {1, 3, 6, 1, 4, 1, 99999};
	struct trap t;

	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "trapv1");

	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);

	zassert_ok(snmp_agent_notify(with_zero, ARRAY_SIZE(with_zero), NULL, 0));
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, with_zero, ARRAY_SIZE(with_zero), 0);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, enterprise, ARRAY_SIZE(enterprise), 6, 7, 0);

	zassert_ok(snmp_agent_notify(without_zero, ARRAY_SIZE(without_zero), NULL, 0));
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, enterprise, ARRAY_SIZE(enterprise), 6, 3, 0);

	/* The last sub-identifier is unsigned, and so is specific-trap */
	zassert_ok(snmp_agent_notify(largest, ARRAY_SIZE(largest), NULL, 0));
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, enterprise, ARRAY_SIZE(enterprise), 6, UINT32_MAX, 0);

	/* Without receivers there is nothing to do, and no error */
	zassert_ok(snmp_agent_set_notification_targets(NULL, 0));
	zassert_ok(snmp_agent_notify(with_zero, ARRAY_SIZE(with_zero), NULL, 0));
	expect_silence(receiver_v2c);

	zassert_ok(snmp_agent_stop());
}

/* RFC 3584 section 3.2 step 1: a standard trap takes its version 1
 * enterprise from the snmpTrapEnterprise.0 binding, which stays among the
 * bindings; any other notification derives it from its own identifier.
 */
ZTEST(snmp_notify, test_standard_trap_enterprise)
{
	static const uint32_t link_down[] = {1, 3, 6, 1, 6, 3, 1, 1, 5, 3};
	static const uint32_t trap_enterprise_inst[] = {1, 3, 6, 1, 6, 3, 1, 1, 4, 3, 0};
	static const uint32_t enterprise[] = {1, 3, 6, 1, 4, 1, 99};
	static const uint32_t notification[] = {1, 3, 6, 1, 4, 1, 99999, 0, 1};
	static const uint32_t own_enterprise[] = {1, 3, 6, 1, 4, 1, 99999};
	const struct snmp_varbind binding = {
		.oid = trap_enterprise_inst,
		.oid_len = ARRAY_SIZE(trap_enterprise_inst),
		.value = {.type = SNMP_TYPE_OID,
			  .oid = {.arcs = enterprise, .len = ARRAY_SIZE(enterprise)}}};
	struct trap t;

	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "trapv1");

	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);

	zassert_ok(snmp_agent_notify(link_down, ARRAY_SIZE(link_down), &binding, 1));
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, link_down, ARRAY_SIZE(link_down), 1);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, enterprise, ARRAY_SIZE(enterprise), 2, 0, 1);
	zassert_equal(snmp_oid_cmp(t.vb_oid, t.vb_oid_len, trap_enterprise_inst,
				   ARRAY_SIZE(trap_enterprise_inst)),
		      0, "The binding must stay");

	/* Without the binding the enterprise is snmpTraps */
	zassert_ok(snmp_agent_notify(link_down, ARRAY_SIZE(link_down), NULL, 0));
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, snmp_traps, ARRAY_SIZE(snmp_traps), 2, 0, 0);

	/* The binding does not name the enterprise of any other notification */
	zassert_ok(snmp_agent_notify(notification, ARRAY_SIZE(notification), &binding, 1));
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, own_enterprise, ARRAY_SIZE(own_enterprise), 6, 1, 1);

	zassert_ok(snmp_agent_stop());
}

/* The OBJECTS of a notification travel in both versions, RFC 3416 4.2.6 and
 * RFC 3584 3.2 step 6, except for Counter64 values, which version 1 cannot
 * carry.
 */
ZTEST(snmp_notify, test_notification_bindings)
{
	static const uint32_t notification[] = {1, 3, 6, 1, 4, 1, 99999, 0, 1};
	static const uint32_t enterprise[] = {1, 3, 6, 1, 4, 1, 99999};
	static const uint32_t level_inst[] = {1, 3, 6, 1, 4, 1, 99999, 1, 2, 0};
	static const uint32_t name_inst[] = {1, 3, 6, 1, 4, 1, 99999, 1, 3, 0};
	static const uint32_t octets_inst[] = {1, 3, 6, 1, 4, 1, 99999, 1, 4, 0};
	const struct snmp_varbind bindings[] = {
		{.oid = level_inst,
		 .oid_len = ARRAY_SIZE(level_inst),
		 .value = {.type = SNMP_TYPE_INTEGER, .i32 = -42}},
		{.oid = name_inst,
		 .oid_len = ARRAY_SIZE(name_inst),
		 .value = {.type = SNMP_TYPE_OCTET_STRING,
			   .octets = {.data = (const uint8_t *)"zephyr", .len = 6}}},
	};
	const struct snmp_varbind counter64 = {
		.oid = octets_inst,
		.oid_len = ARRAY_SIZE(octets_inst),
		.value = {.type = SNMP_TYPE_COUNTER64, .u64 = UINT64_MAX}};
	/* Static: their sizes follow the configuration, the stack does not */
	static uint8_t big[CONFIG_SNMP_MAX_MSG_SIZE];
	static struct trap t;

	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "trapv1");

	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);

	zassert_ok(snmp_agent_notify(notification, ARRAY_SIZE(notification), bindings,
				     ARRAY_SIZE(bindings)));
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, notification, ARRAY_SIZE(notification), ARRAY_SIZE(bindings));
	expect_int32_binding(&t, level_inst, ARRAY_SIZE(level_inst), -42);
	expect_trap(receiver_v1, &t);
	expect_v1(&t, enterprise, ARRAY_SIZE(enterprise), 6, 1, ARRAY_SIZE(bindings));
	expect_int32_binding(&t, level_inst, ARRAY_SIZE(level_inst), -42);

	/* A Counter64 reaches the version 2c receiver only */
	zassert_ok(snmp_agent_notify(notification, ARRAY_SIZE(notification), &counter64, 1));
	expect_trap(receiver_v2c, &t);
	expect_v2c(&t, notification, ARRAY_SIZE(notification), 1);
	zassert_equal(t.vb_tag, SNMP_BER_TAG_COUNTER64);
	expect_silence(receiver_v1);

	/* The message buffer bounds what a notification can carry */
	{
		const struct snmp_varbind huge = {
			.oid = octets_inst,
			.oid_len = ARRAY_SIZE(octets_inst),
			.value = {.type = SNMP_TYPE_OCTET_STRING,
				  .octets = {.data = big, .len = sizeof(big)}}};

		memset(big, 'x', sizeof(big));
		zassert_equal(snmp_agent_notify(notification, ARRAY_SIZE(notification), &huge, 1),
			      -EMSGSIZE);
		expect_silence(receiver_v2c);
	}

	zassert_ok(snmp_agent_stop());
}

/* RFC 3413 section 3.3: a notification goes only to the receivers whose
 * notify view contains it and the names of its bindings.
 */
ZTEST(snmp_notify, test_notify_view)
{
	static const uint32_t own[] = {1, 3, 6, 1, 4, 1, 99999, 0, 7};
	static const uint32_t test_a[] = {TEST_OID_A};
	static const uint32_t a_inst[] = {TEST_OID_A, 0};
	static const uint32_t b_inst[] = {TEST_OID_B, 0};
	static const struct snmp_view_family v2_families[] = {
		{.subtree = snmp_traps, .subtree_len = ARRAY_SIZE(snmp_traps)},
		{.subtree = test_a, .subtree_len = ARRAY_SIZE(test_a)},
	};
	static const struct snmp_view_family v1_families[] = {
		{.subtree = snmp_traps, .subtree_len = ARRAY_SIZE(snmp_traps)},
		{.subtree = own, .subtree_len = ARRAY_SIZE(own)},
	};
	static const struct snmp_view views[] = {
		{"v2", v2_families, ARRAY_SIZE(v2_families)},
		{"v1", v1_families, ARRAY_SIZE(v1_families)},
	};
	static const struct snmp_vacm_group groups[] = {
		{"v2", SNMP_SECURITY_MODEL_V2C, "trapv2"},
		{"v1", SNMP_SECURITY_MODEL_V1, "trapv1"},
	};
	static const struct snmp_vacm_access access[] = {
		{.group_name = "v2", .notify_view = "v2"},
		{.group_name = "v1", .notify_view = "v1"},
	};
	static const struct snmp_vacm_config policy = {
		.groups = groups,
		.group_count = ARRAY_SIZE(groups),
		.access = access,
		.access_count = ARRAY_SIZE(access),
		.views = views,
		.view_count = ARRAY_SIZE(views),
	};
	/* Without the group of the version 1 receiver */
	static const struct snmp_vacm_config v2_only = {
		.groups = groups,
		.group_count = 1,
		.access = access,
		.access_count = ARRAY_SIZE(access),
		.views = views,
		.view_count = ARRAY_SIZE(views),
	};
	const struct snmp_varbind in_v2 = {
		.oid = a_inst, .oid_len = ARRAY_SIZE(a_inst), .value = {.type = SNMP_TYPE_INTEGER}};
	const struct snmp_varbind in_none = {
		.oid = b_inst, .oid_len = ARRAY_SIZE(b_inst), .value = {.type = SNMP_TYPE_INTEGER}};
	struct trap t;

	if (!IS_ENABLED(CONFIG_SNMP_VACM)) {
		ztest_test_skip();
	}

	zassert_ok(snmp_agent_set_vacm(&policy));
	add_target(RECEIVER_V2C_PORT, SNMP_VERSION_V2C, "trapv2");
	add_target(RECEIVER_V1_PORT, SNMP_VERSION_V1, "trapv1");

	/* coldStart is in both views */
	zassert_ok(snmp_agent_start());
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);

	/* A binding outside a view keeps the notification from its receiver */
	zassert_ok(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), &in_v2, 1));
	expect_trap(receiver_v2c, &t);
	expect_silence(receiver_v1);

	zassert_ok(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), &in_none, 1));
	expect_silence(receiver_v2c);
	expect_silence(receiver_v1);

	/* A version 1 receiver is checked with the identifier of version 2,
	 * not with the enterprise of the Trap-PDU
	 */
	zassert_ok(snmp_agent_notify(own, ARRAY_SIZE(own), NULL, 0));
	expect_silence(receiver_v2c);
	expect_trap(receiver_v1, &t);

	/* A receiver without a group gets nothing */
	zassert_ok(snmp_agent_set_vacm(&v2_only));
	zassert_ok(snmp_agent_notify(cold_start, ARRAY_SIZE(cold_start), NULL, 0));
	expect_trap(receiver_v2c, &t);
	expect_silence(receiver_v1);

	/* Without a policy, every receiver gets every notification */
	zassert_ok(snmp_agent_set_vacm(NULL));
	zassert_ok(snmp_agent_notify(own, ARRAY_SIZE(own), &in_none, 1));
	expect_trap(receiver_v2c, &t);
	expect_trap(receiver_v1, &t);

	zassert_ok(snmp_agent_stop());
}

ZTEST_SUITE(snmp_notify, NULL, suite_setup, before, after, suite_teardown);
