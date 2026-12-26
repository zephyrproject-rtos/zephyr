/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>

#include "../../../subsys/net/lib/dhcpv6/dhcpv6.c"
#include "../../../subsys/net/ip/icmpv6.h"

static struct net_in6_addr test_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0x1 } } };
static struct net_in6_addr test_prefix = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					   0, 0, 0, 0, 0, 0, 0, 0 } } };
static uint8_t test_prefix_len = 64;
static uint8_t test_preference;
static uint32_t test_sol_max_rt = 120000;
static uint32_t test_inf_max_rt = 180000;
static struct net_dhcpv6_duid_storage test_serverid;
static struct net_dhcpv6_duid_storage test_other_serverid;
static uint8_t test_expected_tid[DHCPV6_TID_SIZE];
static enum dhcpv6_msg_type test_expected_msg_type;
static uint8_t test_stable_tid_msg_count;
static struct net_mgmt_event_callback net_mgmt_cb;

typedef void (*test_dhcpv6_pkt_fn_t)(struct net_if *iface,
				     struct net_pkt *pkt);

typedef int (*test_dhcpv6_options_fn_t)(struct net_if *iface,
					struct net_pkt *pkt,
					enum dhcpv6_msg_type msg_type);

typedef int (*test_dhcpv6_send_fn_t)(struct net_if *iface);

struct test_dhcpv6_context {
	uint8_t mac[sizeof(struct net_eth_addr)];
	struct net_if *iface;
	test_dhcpv6_pkt_fn_t test_fn;
	struct k_sem tx_sem;
	struct k_sem exchange_complete_sem;
	bool reset_dhcpv6;
};

struct test_dhcpv6_context test_ctx;

static void test_iface_init(struct net_if *iface)
{
	struct test_dhcpv6_context *ctx = net_if_get_device(iface)->data;

	/* Generate and assign MAC. */
	/* 00-00-5E-00-53-xx Documentation RFC 7042 */
	ctx->mac[0] = 0x00;
	ctx->mac[1] = 0x00;
	ctx->mac[2] = 0x5E;
	ctx->mac[3] = 0x00;
	ctx->mac[4] = 0x53;
	ctx->mac[5] = 0x00;

	net_if_set_link_addr(iface, ctx->mac, sizeof(ctx->mac), NET_LINK_ETHERNET);
}

static bool is_dhcpv6_client_msg(struct net_pkt *pkt)
{
	struct net_pkt_cursor backup;
	struct net_ipv6_hdr ip_hdr;
	struct net_udp_hdr udp_hdr;
	bool ret = false;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (net_pkt_read(pkt, &ip_hdr, sizeof(ip_hdr)) == 0 &&
	    ip_hdr.nexthdr == NET_IPPROTO_UDP &&
	    net_pkt_read(pkt, &udp_hdr, sizeof(udp_hdr)) == 0 &&
	    udp_hdr.dst_port == net_htons(DHCPV6_SERVER_PORT)) {
		ret = true;
	}

	net_pkt_cursor_restore(pkt, &backup);

	return ret;
}

static int test_send(const struct device *dev, struct net_pkt *pkt)
{
	struct test_dhcpv6_context *ctx = dev->data;

	/* Neighbor Discovery traffic is not of interest. */
	if (!is_dhcpv6_client_msg(pkt)) {
		return 0;
	}

	if (ctx->test_fn != NULL) {
		ctx->test_fn(net_pkt_iface(pkt), pkt);
	}

	k_sem_give(&ctx->tx_sem);

	return 0;
}

static DEVICE_API(dummy, test_if_api) = {
	.iface_api.init = test_iface_init,
	.send = test_send,
};

NET_DEVICE_INIT(test_dhcpv6, "test_dhcpv6", NULL, NULL, &test_ctx, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &test_if_api,
		DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), NET_IPV6_MTU);

static void set_dhcpv6_test_fn(test_dhcpv6_pkt_fn_t test_fn)
{
	test_ctx.test_fn = test_fn;
}

static void set_test_addr_on_iface(struct net_if *iface)
{
	memcpy(&test_ctx.iface->config.dhcpv6.addr, &test_addr,
	       sizeof(test_ctx.iface->config.dhcpv6.addr));
	memcpy(&test_ctx.iface->config.dhcpv6.prefix, &test_prefix,
	       sizeof(test_ctx.iface->config.dhcpv6.prefix));
	test_ctx.iface->config.dhcpv6.prefix_len = test_prefix_len;
}

static void clear_test_addr_on_iface(struct net_if *iface)
{
	memset(&test_ctx.iface->config.dhcpv6.addr, 0,
	       sizeof(test_ctx.iface->config.dhcpv6.addr));
	memset(&test_ctx.iface->config.dhcpv6.prefix, 0,
	       sizeof(test_ctx.iface->config.dhcpv6.prefix));
	test_ctx.iface->config.dhcpv6.prefix_len = 0;
}

static void generate_fake_server_duid(struct net_dhcpv6_duid_storage *serverid,
				      uint8_t id)
{
	struct dhcpv6_duid_ll *duid_ll =
				(struct dhcpv6_duid_ll *)&serverid->duid.buf;
	uint8_t fake_mac[] = { 0x01, 0x02, 0x03, 0x04, 0x05, id };

	memset(serverid, 0, sizeof(*serverid));

	UNALIGNED_PUT(net_htons(DHCPV6_DUID_TYPE_LL),
		      UNALIGNED_MEMBER_ADDR(serverid, duid.type));
	UNALIGNED_PUT(net_htons(DHCPV6_HARDWARE_ETHERNET_TYPE),
		      UNALIGNED_MEMBER_ADDR(duid_ll, hw_type));
	memcpy(duid_ll->ll_addr, fake_mac, sizeof(fake_mac));

	serverid->length = DHCPV6_DUID_LL_HEADER_SIZE + sizeof(fake_mac);
}

static void set_fake_server_duid(struct net_if *iface)
{
	memcpy(&iface->config.dhcpv6.serverid, &test_serverid,
	       sizeof(test_serverid));
}

static int add_max_rt_options(struct net_pkt *pkt)
{
	int ret;

	ret = dhcpv6_add_option_header(pkt, DHCPV6_OPTION_CODE_SOL_MAX_RT,
				       sizeof(uint32_t));
	if (ret < 0) {
		return ret;
	}

	ret = net_pkt_write_be32(pkt, test_sol_max_rt / MSEC_PER_SEC);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_header(pkt, DHCPV6_OPTION_CODE_INF_MAX_RT,
				       sizeof(uint32_t));
	if (ret < 0) {
		return ret;
	}

	return net_pkt_write_be32(pkt, test_inf_max_rt / MSEC_PER_SEC);
}

#define TEST_MSG_SIZE 256

static struct net_pkt *test_dhcpv6_create_message(
		struct net_if *iface, enum dhcpv6_msg_type msg_type,
		test_dhcpv6_options_fn_t set_options_fn)
{
	struct net_in6_addr *local_addr;
	struct net_in6_addr peer_addr;
	struct net_pkt *pkt;

	local_addr = net_if_ipv6_get_ll(iface, NET_ADDR_ANY_STATE);
	if (local_addr == NULL) {
		return NULL;
	}

	/* Create a peer address from my address but invert the last byte
	 * so that the address is not the same. This is needed as we drop
	 * the packet if source address is our own address.
	 */
	memcpy(&peer_addr, local_addr, sizeof(peer_addr));
	peer_addr.s6_addr[15] = ~peer_addr.s6_addr[15];

	pkt = net_pkt_alloc_with_buffer(iface, TEST_MSG_SIZE, NET_AF_INET6,
					NET_IPPROTO_UDP, K_FOREVER);
	if (pkt == NULL) {
		return NULL;
	}

	if (net_ipv6_create(pkt, &peer_addr, local_addr) < 0 ||
	    net_udp_create(pkt, net_htons(DHCPV6_SERVER_PORT),
			   net_htons(DHCPV6_CLIENT_PORT)) < 0) {
		goto fail;
	}

	dhcpv6_generate_tid(iface);

	if (dhcpv6_add_header(pkt, msg_type, iface->config.dhcpv6.tid) < 0) {
		goto fail;
	}

	if (set_options_fn(iface, pkt, msg_type) < 0) {
		goto fail;
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_UDP);
	net_pkt_cursor_init(pkt);

	return pkt;

fail:
	net_pkt_unref(pkt);

	return NULL;
}

static void evt_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
			struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (mgmt_event == NET_EVENT_IF_UP) {
		struct net_in6_addr lladdr;

		net_ipv6_addr_create_iid(&lladdr, net_if_get_link_addr(test_ctx.iface));
		(void)net_if_ipv6_addr_add(test_ctx.iface, &lladdr, NET_ADDR_AUTOCONF, 0);
	}
}

static void *dhcpv6_tests_setup(void)
{
	struct net_in6_addr lladdr;

	test_ctx.iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));

	net_ipv6_addr_create_iid(&lladdr, net_if_get_link_addr(test_ctx.iface));
	(void)net_if_ipv6_addr_add(test_ctx.iface, &lladdr, NET_ADDR_AUTOCONF, 0);

	k_sem_init(&test_ctx.tx_sem, 0, 1);
	k_sem_init(&test_ctx.exchange_complete_sem, 0, 1);

	generate_fake_server_duid(&test_serverid, 0x06);
	generate_fake_server_duid(&test_other_serverid, 0x07);

	net_mgmt_init_event_callback(&net_mgmt_cb, evt_handler, NET_EVENT_IF_UP);
	net_mgmt_add_event_callback(&net_mgmt_cb);

	return NULL;
}

static void dhcpv6_tests_before(void *fixture)
{
	ARG_UNUSED(fixture);

	test_ctx.reset_dhcpv6 = false;

	set_dhcpv6_test_fn(NULL);
	k_sem_reset(&test_ctx.tx_sem);
	k_sem_reset(&test_ctx.exchange_complete_sem);

	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	zassert_ok(dhcpv6_generate_client_duid(test_ctx.iface),
		   "Cannot generate client DUID");
	test_ctx.iface->config.dhcpv6.state = NET_DHCPV6_DISABLED;
	test_ctx.iface->config.dhcpv6.addr_iaid = 10;
	test_ctx.iface->config.dhcpv6.prefix_iaid = 20;
	test_ctx.iface->config.dhcpv6.exchange_start = k_uptime_get();
	test_ctx.iface->config.dhcpv6.sol_max_rt = DHCPV6_SOL_MAX_RT;
	test_ctx.iface->config.dhcpv6.inf_max_rt = DHCPV6_INF_MAX_RT;
	test_ctx.iface->config.dhcpv6.params = (struct net_dhcpv6_params){
		.request_addr = true,
		.request_prefix = true,
	};

	test_preference = 100;

	net_if_ipv6_addr_rm(test_ctx.iface, &test_addr);
	net_if_ipv6_prefix_rm(test_ctx.iface, &test_prefix, test_prefix_len);
}

ZTEST(dhcpv6_tests, test_client_duid_rejects_too_large_link_addr)
{
	struct net_linkaddr *lladdr = net_if_get_link_addr(test_ctx.iface);
	uint8_t old_len = lladdr->len;
	int ret;

	lladdr->len = sizeof(test_ctx.iface->config.dhcpv6.clientid.duid.buf) -
		      DHCPV6_DUID_LL_HEADER_SIZE + 1;

	ret = dhcpv6_generate_client_duid(test_ctx.iface);
	zassert_equal(ret, -EMSGSIZE, "Expected oversized DUID failure, got %d", ret);

	lladdr->len = old_len;
	zassert_ok(dhcpv6_generate_client_duid(test_ctx.iface),
		   "Cannot restore client DUID");
}

static void dhcpv6_tests_after(void *fixture)
{
	ARG_UNUSED(fixture);

	set_dhcpv6_test_fn(NULL);

	if (test_ctx.reset_dhcpv6) {
		net_dhcpv6_stop(test_ctx.iface);
	}
}

static void verify_dhcpv6_header(struct net_if *iface, struct net_pkt *pkt,
				 enum dhcpv6_msg_type msg_type)
{
	uint8_t tid[DHCPV6_TID_SIZE];
	uint8_t type;
	int ret;

	(void)net_pkt_skip(pkt, NET_IPV6UDPH_LEN);

	ret = net_pkt_read_u8(pkt, &type);
	zassert_ok(ret, "DHCPv6 header incomplete (type)");
	zassert_equal(type, msg_type, "Invalid message type");

	ret = net_pkt_read(pkt, tid, sizeof(tid));
	zassert_ok(ret, "DHCPv6 header incomplete (tid)");
	zassert_mem_equal(tid, iface->config.dhcpv6.tid, sizeof(tid),
			  "Transaction ID doesn't match ID of the current exchange");
}

static void verify_stable_tid_message(struct net_if *iface, struct net_pkt *pkt)
{
	uint8_t tid[DHCPV6_TID_SIZE];
	uint8_t type;
	int ret;

	ARG_UNUSED(iface);

	(void)net_pkt_skip(pkt, NET_IPV6UDPH_LEN);

	ret = net_pkt_read_u8(pkt, &type);
	zassert_ok(ret, "DHCPv6 header incomplete (type)");
	zassert_equal(type, test_expected_msg_type,
		      "Invalid message type %u, expected %u",
		      type, test_expected_msg_type);

	ret = net_pkt_read(pkt, tid, sizeof(tid));
	zassert_ok(ret, "DHCPv6 header incomplete (tid)");
	zassert_mem_equal(tid, test_expected_tid, sizeof(tid),
			  "Transaction ID changed between retransmissions");

	test_stable_tid_msg_count++;
}

static void verify_dhcpv6_clientid(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_dhcpv6_duid_storage duid;
	int ret;

	ret = dhcpv6_find_clientid(pkt, &duid);
	zassert_ok(ret, "Missing Client ID option");
	zassert_equal(duid.length, iface->config.dhcpv6.clientid.length,
		      "Invalid Client ID length");
	zassert_mem_equal(&duid.duid, &iface->config.dhcpv6.clientid.duid,
			  duid.length, "Invalid Client ID value");
}

static void verify_dhcpv6_serverid(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_dhcpv6_duid_storage duid;
	int ret;

	ret = dhcpv6_find_serverid(pkt, &duid);
	zassert_ok(ret, "Missing Server ID option");
	zassert_equal(duid.length, iface->config.dhcpv6.serverid.length,
		      "Invalid Server ID length");
	zassert_mem_equal(&duid.duid, &iface->config.dhcpv6.serverid.duid,
			  duid.length, "Invalid Server ID value");
}

static void verify_dhcpv6_no_serverid(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_dhcpv6_duid_storage duid;
	int ret;

	ret = dhcpv6_find_serverid(pkt, &duid);
	zassert_not_equal(ret, 0, "Server ID option should not be present");
}

static void verify_dhcpv6_elapsed_time(struct net_if *iface, struct net_pkt *pkt,
				       uint16_t min_accepted, uint16_t max_accepted)
{
	struct net_pkt_cursor backup;
	uint16_t elapsed_time;
	uint16_t length;
	int ret;

	net_pkt_cursor_backup(pkt, &backup);

	ret = dhcpv6_find_option(pkt, DHCPV6_OPTION_CODE_ELAPSED_TIME, &length);
	zassert_ok(ret, "Missing Elapsed time option");
	zassert_equal(length, sizeof(uint16_t), "Invalid Elapsed time length");

	ret = net_pkt_read_be16(pkt, &elapsed_time);
	zassert_ok(ret, "Failed to read Elapsed time option");
	zassert_between_inclusive(elapsed_time, min_accepted, max_accepted,
				  "Elapsed time not in accepted range");

	net_pkt_cursor_restore(pkt, &backup);
}

static void verify_dhcpv6_ia_na(struct net_if *iface, struct net_pkt *pkt,
				struct net_in6_addr *addr)
{
	struct dhcpv6_ia_na ia_na;
	int ret;

	ret = dhcpv6_find_ia_na(pkt, &ia_na);
	zassert_ok(ret, "Missing IA NA option");
	zassert_equal(ia_na.iaid, iface->config.dhcpv6.addr_iaid,
		      "Incorrect IA NA IAID");
	zassert_equal(ia_na.t1, 0, "T1 should be set to 0 by the client");
	zassert_equal(ia_na.t2, 0, "T2 should be set to 0 by the client");

	if (addr == NULL) {
		zassert_equal(ia_na.iaaddr.status, DHCPV6_STATUS_NO_ADDR_AVAIL,
			      "Address should not be present");
		return;
	}

	zassert_equal(ia_na.iaaddr.status, DHCPV6_STATUS_SUCCESS, "Invalid status");
	zassert_equal(ia_na.iaaddr.preferred_lifetime, 0,
		      "Preferred lifetime should be set to 0 by the client");
	zassert_equal(ia_na.iaaddr.valid_lifetime, 0,
		      "Valid lifetime should be set to 0 by the client");
	zassert_mem_equal(&ia_na.iaaddr.addr, addr, sizeof(ia_na.iaaddr.addr),
			  "Incorrect address");
}

static void verify_dhcpv6_ia_pd(struct net_if *iface, struct net_pkt *pkt,
				struct net_in6_addr *prefix, uint8_t prefix_len)
{
	struct dhcpv6_ia_pd ia_pd;
	int ret;

	ret = dhcpv6_find_ia_pd(pkt, &ia_pd);
	zassert_ok(ret, "Missing IA PD option");
		zassert_equal(ia_pd.iaid, iface->config.dhcpv6.prefix_iaid,
		      "Incorrect IA PD IAID");
	zassert_equal(ia_pd.t1, 0, "T1 should be set to 0 by the client");
	zassert_equal(ia_pd.t2, 0, "T2 should be set to 0 by the client");

	if (prefix == NULL) {
		zassert_equal(ia_pd.iaprefix.status, DHCPV6_STATUS_NO_PREFIX_AVAIL,
			      "Prefix should not be present");
		return;
	}

	zassert_equal(ia_pd.iaprefix.status, DHCPV6_STATUS_SUCCESS, "Invalid status");
	zassert_equal(ia_pd.iaprefix.preferred_lifetime, 0,
		      "Preferred lifetime should be set to 0 by the client");
	zassert_equal(ia_pd.iaprefix.valid_lifetime, 0,
		      "Valid lifetime should be set to 0 by the client");
	zassert_equal(ia_pd.iaprefix.prefix_len, prefix_len,
		      "Incorrect prefix length");
	zassert_mem_equal(&ia_pd.iaprefix.prefix, prefix,
			  sizeof(ia_pd.iaprefix.prefix), "Incorrect prefix");
}

static void verify_dhcpv6_no_reconfigure_accept(struct net_if *iface,
						struct net_pkt *pkt)
{
	struct net_pkt_cursor backup;
	uint16_t length;
	int ret;

	net_pkt_cursor_backup(pkt, &backup);

	ret = dhcpv6_find_option(pkt, DHCPV6_OPTION_CODE_RECONF_ACCEPT, &length);
	zassert_not_equal(ret, 0, "Reconfigure accept option should not be present");

	net_pkt_cursor_restore(pkt, &backup);
}

static void verify_dhcpv6_oro_option(struct net_if *iface, struct net_pkt *pkt,
				     enum dhcpv6_option_code option)
{
	struct net_pkt_cursor backup;
	uint16_t length;
	uint16_t oro;
	int ret;

	net_pkt_cursor_backup(pkt, &backup);

	ret = dhcpv6_find_option(pkt, DHCPV6_OPTION_CODE_ORO, &length);
	zassert_ok(ret, "ORO option not found");
	zassert_true(length >= sizeof(uint16_t) && length % sizeof(uint16_t) == 0,
		     "Invalid ORO length");

	while (length >= sizeof(uint16_t)) {
		ret = net_pkt_read_be16(pkt, &oro);
		zassert_ok(ret, "ORO read error");
		length -= sizeof(uint16_t);

		if (oro == option) {
			break;
		}
	}

	zassert_equal(oro, option, "Requested option %u is not present", option);

	net_pkt_cursor_restore(pkt, &backup);
}

static void verify_dhcpv6_oro_sol_max_rt(struct net_if *iface,
					 struct net_pkt *pkt)
{
	verify_dhcpv6_oro_option(iface, pkt, DHCPV6_OPTION_CODE_SOL_MAX_RT);
}

static void verify_dhcpv6_oro_inf_max_rt(struct net_if *iface,
					 struct net_pkt *pkt)
{
	verify_dhcpv6_oro_option(iface, pkt, DHCPV6_OPTION_CODE_INF_MAX_RT);
}

static void verify_dhcpv6_oro_info_refresh_time(struct net_if *iface,
						struct net_pkt *pkt)
{
	verify_dhcpv6_oro_option(iface, pkt, DHCPV6_OPTION_CODE_INFORMATION_REFRESH_TIME);
}

static void verify_solicit_message(struct net_if *iface, struct net_pkt *pkt)
{
	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_SOLICIT);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_no_serverid(iface, pkt);
	verify_dhcpv6_elapsed_time(iface, pkt, 0, 10);
	verify_dhcpv6_ia_na(iface, pkt, NULL);
	verify_dhcpv6_ia_pd(iface, pkt, NULL, 0);
	verify_dhcpv6_no_reconfigure_accept(iface, pkt);
	verify_dhcpv6_oro_sol_max_rt(iface, pkt);
}

/* Verify that outgoing DHCPv6 Solicit has a valid format and includes all
 * mandatory options.
 */
ZTEST(dhcpv6_tests, test_solicit_message_format)
{
	int ret;

	set_dhcpv6_test_fn(verify_solicit_message);

	ret = dhcpv6_send_solicit(test_ctx.iface);
	zassert_ok(ret, "dhcpv6_send_solicit failed");

	ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
	zassert_ok(ret, "Packet not transmitted");
}

static void verify_info_request_message(struct net_if *iface, struct net_pkt *pkt)
{
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_INFORMATION_REQUEST);
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_no_serverid(iface, pkt);
	verify_dhcpv6_elapsed_time(iface, pkt, 0, 10);
	verify_dhcpv6_oro_inf_max_rt(iface, pkt);
	verify_dhcpv6_oro_info_refresh_time(iface, pkt);
}

ZTEST(dhcpv6_tests, test_info_request_message_format)
{
	int ret;

	set_dhcpv6_test_fn(verify_info_request_message);

	ret = dhcpv6_send_info_request(test_ctx.iface);
	zassert_ok(ret, "dhcpv6_send_info_request failed");

	ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
	zassert_ok(ret, "Packet not transmitted");
}

static void verify_request_message(struct net_if *iface, struct net_pkt *pkt)
{
	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_REQUEST);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_serverid(iface, pkt);
	verify_dhcpv6_elapsed_time(iface, pkt, 0, 10);
	verify_dhcpv6_ia_na(iface, pkt, NULL);
	verify_dhcpv6_ia_pd(iface, pkt, NULL, 0);
	verify_dhcpv6_no_reconfigure_accept(iface, pkt);
	verify_dhcpv6_oro_sol_max_rt(iface, pkt);
}

/* Verify that outgoing DHCPv6 Request has a valid format and includes all
 * mandatory options.
 */
ZTEST(dhcpv6_tests, test_request_message_format)
{
	int ret;

	set_fake_server_duid(test_ctx.iface);
	set_dhcpv6_test_fn(verify_request_message);

	ret = dhcpv6_send_request(test_ctx.iface);
	zassert_ok(ret, "dhcpv6_send_request failed");

	ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
	zassert_ok(ret, "Packet not transmitted");
}

static void verify_confirm_message(struct net_if *iface, struct net_pkt *pkt)
{
	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_CONFIRM);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_no_serverid(iface, pkt);
	verify_dhcpv6_elapsed_time(iface, pkt, 0, 10);
	verify_dhcpv6_ia_na(iface, pkt, &test_addr);
}

/* Verify that outgoing DHCPv6 Confirm has a valid format and includes all
 * mandatory options.
 */
ZTEST(dhcpv6_tests, test_confirm_message_format)
{
	int ret;

	set_test_addr_on_iface(test_ctx.iface);
	set_dhcpv6_test_fn(verify_confirm_message);

	ret = dhcpv6_send_confirm(test_ctx.iface);
	zassert_ok(ret, "dhcpv6_send_confirm failed");

	ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
	zassert_ok(ret, "Packet not transmitted");
}

void verify_renew_message(struct net_if *iface, struct net_pkt *pkt)
{
	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_RENEW);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_serverid(iface, pkt);
	verify_dhcpv6_elapsed_time(iface, pkt, 0, 10);
	verify_dhcpv6_ia_na(iface, pkt, &test_addr);
	verify_dhcpv6_ia_pd(iface, pkt, &test_prefix, test_prefix_len);
	verify_dhcpv6_oro_sol_max_rt(iface, pkt);
}

/* Verify that outgoing DHCPv6 Renew has a valid format and includes all
 * mandatory options.
 */
ZTEST(dhcpv6_tests, test_renew_message_format)
{
	int ret;

	set_test_addr_on_iface(test_ctx.iface);
	set_fake_server_duid(test_ctx.iface);
	set_dhcpv6_test_fn(verify_renew_message);

	ret = dhcpv6_send_renew(test_ctx.iface);
	zassert_ok(ret, "dhcpv6_send_renew failed");

	ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
	zassert_ok(ret, "Packet not transmitted");
}

static void verify_rebind_message(struct net_if *iface, struct net_pkt *pkt)
{
	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_REBIND);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_no_serverid(iface, pkt);
	verify_dhcpv6_elapsed_time(iface, pkt, 0, 10);
	verify_dhcpv6_ia_na(iface, pkt, &test_addr);
	verify_dhcpv6_ia_pd(iface, pkt, &test_prefix, test_prefix_len);
	verify_dhcpv6_oro_sol_max_rt(iface, pkt);
}

/* Verify that outgoing DHCPv6 Rebind has a valid format and includes all
 * mandatory options.
 */
ZTEST(dhcpv6_tests, test_rebind_message_format)
{
	int ret;

	set_test_addr_on_iface(test_ctx.iface);
	set_dhcpv6_test_fn(verify_rebind_message);

	ret = dhcpv6_send_rebind(test_ctx.iface);
	zassert_ok(ret, "dhcpv6_send_rebind failed");

	ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
	zassert_ok(ret, "Packet not transmitted");
}

ZTEST(dhcpv6_tests, test_retransmissions_keep_transaction_id)
{
	static const struct {
		enum dhcpv6_msg_type type;
		test_dhcpv6_send_fn_t send_fn;
		bool needs_serverid;
		bool needs_addr;
	} test_cases[] = {
		{ DHCPV6_MSG_TYPE_SOLICIT, dhcpv6_send_solicit, false, false },
		{ DHCPV6_MSG_TYPE_INFORMATION_REQUEST, dhcpv6_send_info_request,
		  false, false },
		{ DHCPV6_MSG_TYPE_REQUEST, dhcpv6_send_request, true, false },
		{ DHCPV6_MSG_TYPE_CONFIRM, dhcpv6_send_confirm, false, true },
		{ DHCPV6_MSG_TYPE_RENEW, dhcpv6_send_renew, true, true },
		{ DHCPV6_MSG_TYPE_REBIND, dhcpv6_send_rebind, false, true },
	};
	int ret;

	set_dhcpv6_test_fn(verify_stable_tid_message);

	for (size_t i = 0; i < ARRAY_SIZE(test_cases); i++) {
		test_expected_tid[0] = 0x10;
		test_expected_tid[1] = 0x20;
		test_expected_tid[2] = test_cases[i].type;
		test_expected_msg_type = test_cases[i].type;
		test_stable_tid_msg_count = 0;

		memcpy(test_ctx.iface->config.dhcpv6.tid, test_expected_tid,
		       sizeof(test_expected_tid));

		if (test_cases[i].needs_serverid) {
			set_fake_server_duid(test_ctx.iface);
		}

		if (test_cases[i].needs_addr) {
			set_test_addr_on_iface(test_ctx.iface);
		} else {
			clear_test_addr_on_iface(test_ctx.iface);
		}

		ret = test_cases[i].send_fn(test_ctx.iface);
		zassert_ok(ret, "First DHCPv6 message send failed");
		ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
		zassert_ok(ret, "First DHCPv6 packet not transmitted");

		ret = test_cases[i].send_fn(test_ctx.iface);
		zassert_ok(ret, "Retransmitted DHCPv6 message send failed");
		ret = k_sem_take(&test_ctx.tx_sem, K_SECONDS(1));
		zassert_ok(ret, "Retransmitted DHCPv6 packet not transmitted");

		zassert_equal(test_stable_tid_msg_count, 2,
			      "Unexpected transmitted DHCPv6 packet count");
	}
}

static int set_generic_client_options(struct net_if *iface, struct net_pkt *pkt,
				      enum dhcpv6_msg_type msg_type)
{
	int ret;

	/* Simulate a minimum subset of valid options */
	ret = dhcpv6_add_option_clientid(pkt, &iface->config.dhcpv6.clientid);
	if (ret < 0) {
		return ret;
	}

	if (msg_type == DHCPV6_MSG_TYPE_REQUEST ||
	    msg_type == DHCPV6_MSG_TYPE_RENEW ||
	    msg_type == DHCPV6_MSG_TYPE_RELEASE ||
	    msg_type == DHCPV6_MSG_TYPE_DECLINE) {
		ret = dhcpv6_add_option_serverid(pkt, &test_serverid);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/* Verify that DHCPv6 client rejects all messages other than Advertise, Reply
 * and Reconfigure.
 */
ZTEST(dhcpv6_tests, test_input_reject_client_initiated_messages)
{

	enum dhcpv6_msg_type type;
	enum net_verdict result;
	struct net_pkt *pkt;

	test_ctx.iface->config.dhcpv6.state = NET_DHCPV6_INIT;

	for (type = DHCPV6_MSG_TYPE_SOLICIT;
	     type <= DHCPV6_MSG_TYPE_RELAY_REPL; type++) {
		if (type == DHCPV6_MSG_TYPE_ADVERTISE ||
		    type == DHCPV6_MSG_TYPE_REPLY ||
		    type == DHCPV6_MSG_TYPE_RECONFIGURE) {
			continue;
		}

		pkt = test_dhcpv6_create_message(test_ctx.iface, type,
						 set_generic_client_options);
		zassert_not_null(pkt, "Failed to create fake pkt");

		result = net_ipv6_input(pkt);
		zassert_equal(result, NET_DROP, "Should've drop the message");

		net_pkt_unref(pkt);
	}
}

static int set_advertise_options(struct net_if *iface, struct net_pkt *pkt,
				 enum dhcpv6_msg_type msg_type)
{
	struct dhcpv6_ia_na test_ia_na = {
		.iaid = iface->config.dhcpv6.addr_iaid,
		.t1 = 60,
		.t2 = 120,
		.iaaddr.addr = test_addr,
		.iaaddr.preferred_lifetime = 120,
		.iaaddr.valid_lifetime = 240,
	};
	struct dhcpv6_ia_pd test_ia_pd = {
		.iaid = iface->config.dhcpv6.prefix_iaid,
		.t1 = 60,
		.t2 = 120,
		.iaprefix.prefix = test_prefix,
		.iaprefix.prefix_len = test_prefix_len,
		.iaprefix.preferred_lifetime = 120,
		.iaprefix.valid_lifetime = 240,
	};
	int ret;

	ret = dhcpv6_add_option_clientid(pkt, &iface->config.dhcpv6.clientid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_serverid(pkt, &test_serverid);
	if (ret < 0) {
		return ret;
	}

	if (test_ctx.iface->config.dhcpv6.params.request_addr) {
		ret = dhcpv6_add_option_ia_na(pkt, &test_ia_na, true);
		if (ret < 0) {
			return ret;
		}
	}

	if (test_ctx.iface->config.dhcpv6.params.request_prefix) {
		ret = dhcpv6_add_option_ia_pd(pkt, &test_ia_pd, true);
		if (ret < 0) {
			return ret;
		}
	}

	/* Server specific options */
	ret = dhcpv6_add_option_header(pkt, DHCPV6_OPTION_CODE_PREFERENCE,
				       DHCPV6_OPTION_PREFERENCE_SIZE);
	if (ret < 0) {
		return ret;
	}

	ret = net_pkt_write_u8(pkt, test_preference);
	if (ret < 0) {
		return ret;
	}

	ret = add_max_rt_options(pkt);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

/* Verify that DHCPv6 client only accepts Advertise messages in Soliciting state */
ZTEST(dhcpv6_tests, test_input_advertise)
{
	enum net_verdict result;
	struct net_pkt *pkt;
	enum net_dhcpv6_state state;

	for (state = NET_DHCPV6_DISABLED; state <= NET_DHCPV6_BOUND; state++) {
		test_ctx.iface->config.dhcpv6.state = state;

		pkt = test_dhcpv6_create_message(test_ctx.iface,
						 DHCPV6_MSG_TYPE_ADVERTISE,
						 set_advertise_options);
		zassert_not_null(pkt, "Failed to create pkt");

		result = net_ipv6_input(pkt);

		switch (state) {
		case NET_DHCPV6_SOLICITING:
			zassert_equal(result, NET_OK, "Message should've been processed");

			/* Verify that Advertise actually updated DHPCv6 context. */
			zassert_equal(test_ctx.iface->config.dhcpv6.server_preference,
				      test_preference, "Preference not set");
			zassert_equal(test_ctx.iface->config.dhcpv6.serverid.length,
				      test_serverid.length, "Invalid Server ID length");
			zassert_mem_equal(&test_ctx.iface->config.dhcpv6.serverid.duid,
					  &test_serverid.duid, test_serverid.length,
					  "Invalid Server ID value");
			zassert_equal(test_ctx.iface->config.dhcpv6.sol_max_rt,
				      test_sol_max_rt, "Invalid SOL_MAX_RT value");
			zassert_equal(test_ctx.iface->config.dhcpv6.inf_max_rt,
				      test_inf_max_rt, "Invalid INF_MAX_RT value");

			break;
		default:
			zassert_equal(result, NET_DROP, "Should've drop the message");
			break;

		}

		net_pkt_unref(pkt);
	}
}

static int set_reply_options(struct net_if *iface, struct net_pkt *pkt,
			     enum dhcpv6_msg_type msg_type)
{
	struct dhcpv6_ia_na test_ia_na = {
		.iaid = iface->config.dhcpv6.addr_iaid,
		.t1 = 60,
		.t2 = 120,
		.iaaddr.addr = test_addr,
		.iaaddr.preferred_lifetime = 120,
		.iaaddr.valid_lifetime = 240,
	};
	struct dhcpv6_ia_pd test_ia_pd = {
		.iaid = iface->config.dhcpv6.prefix_iaid,
		.t1 = 60,
		.t2 = 120,
		.iaprefix.prefix = test_prefix,
		.iaprefix.prefix_len = test_prefix_len,
		.iaprefix.preferred_lifetime = 120,
		.iaprefix.valid_lifetime = 240,
	};
	int ret;

	ret = dhcpv6_add_option_clientid(pkt, &iface->config.dhcpv6.clientid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_serverid(pkt, &test_serverid);
	if (ret < 0) {
		return ret;
	}

	if (iface->config.dhcpv6.state == NET_DHCPV6_CONFIRMING) {
		ret = dhcpv6_add_option_header(
			pkt, DHCPV6_OPTION_CODE_STATUS_CODE,
			DHCPV6_OPTION_STATUS_CODE_HEADER_SIZE);
		if (ret < 0) {
			return ret;
		}

		ret = net_pkt_write_be16(pkt, DHCPV6_STATUS_SUCCESS);
		if (ret < 0) {
			return ret;
		}

		return 0;
	}

	ret = dhcpv6_add_option_ia_na(pkt, &test_ia_na, true);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_ia_pd(pkt, &test_ia_pd, true);
	if (ret < 0) {
		return ret;
	}

	ret = add_max_rt_options(pkt);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static int set_reply_options_other_server(struct net_if *iface, struct net_pkt *pkt,
					  enum dhcpv6_msg_type msg_type)
{
	struct dhcpv6_ia_na test_ia_na = {
		.iaid = iface->config.dhcpv6.addr_iaid,
		.t1 = 60,
		.t2 = 120,
		.iaaddr.addr = test_addr,
		.iaaddr.preferred_lifetime = 120,
		.iaaddr.valid_lifetime = 240,
	};
	struct dhcpv6_ia_pd test_ia_pd = {
		.iaid = iface->config.dhcpv6.prefix_iaid,
		.t1 = 60,
		.t2 = 120,
		.iaprefix.prefix = test_prefix,
		.iaprefix.prefix_len = test_prefix_len,
		.iaprefix.preferred_lifetime = 120,
		.iaprefix.valid_lifetime = 240,
	};
	int ret;

	ret = dhcpv6_add_option_clientid(pkt, &iface->config.dhcpv6.clientid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_serverid(pkt, &test_other_serverid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_ia_na(pkt, &test_ia_na, true);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_ia_pd(pkt, &test_ia_pd, true);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static int set_info_reply_options(struct net_if *iface, struct net_pkt *pkt,
				  enum dhcpv6_msg_type msg_type)
{
	int ret;

	ret = dhcpv6_add_option_clientid(pkt, &iface->config.dhcpv6.clientid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_serverid(pkt, &test_serverid);
	if (ret < 0) {
		return ret;
	}

	return add_max_rt_options(pkt);
}

/* Verify that DHCPv6 client accepts Reply messages in Requesting, Confirming,
 * Renewing, Rebinding and Information-requesting states.
 */
ZTEST(dhcpv6_tests, test_input_reply)
{
	enum net_verdict result;
	struct net_pkt *pkt;
	enum net_dhcpv6_state state;

	for (state = NET_DHCPV6_DISABLED; state <= NET_DHCPV6_BOUND; state++) {
		test_ctx.iface->config.dhcpv6.state = state;

		set_fake_server_duid(test_ctx.iface);
		clear_test_addr_on_iface(test_ctx.iface);

		pkt = test_dhcpv6_create_message(test_ctx.iface,
						 DHCPV6_MSG_TYPE_REPLY,
						 state == NET_DHCPV6_INFO_REQUESTING ?
						 set_info_reply_options : set_reply_options);
		zassert_not_null(pkt, "Failed to create pkt");

		result = net_ipv6_input(pkt);

		switch (state) {
		case NET_DHCPV6_CONFIRMING:
		case NET_DHCPV6_REQUESTING:
		case NET_DHCPV6_RENEWING:
		case NET_DHCPV6_REBINDING:
		case NET_DHCPV6_INFO_REQUESTING:
			zassert_equal(result, NET_OK, "Message should've been processed");

			/* Confirm is an exception, as it does not update
			 * address on an interface (only status OK is expected).
			 */
			if (state == NET_DHCPV6_CONFIRMING ||
			    state == NET_DHCPV6_INFO_REQUESTING) {
				zassert_equal(test_ctx.iface->config.dhcpv6.sol_max_rt,
					      test_sol_max_rt, "Invalid SOL_MAX_RT value");
				zassert_equal(test_ctx.iface->config.dhcpv6.inf_max_rt,
					      test_inf_max_rt, "Invalid INF_MAX_RT value");
				break;
			}

			/* Verify that Reply actually updated DHPCv6 context. */
			zassert_mem_equal(&test_ctx.iface->config.dhcpv6.addr,
					  &test_addr, sizeof(test_addr),
					  "Invalid address (state %s)",
					  net_dhcpv6_state_name(state));
			zassert_mem_equal(&test_ctx.iface->config.dhcpv6.prefix,
					  &test_prefix, sizeof(test_prefix),
					  "Invalid prefix (state %s)",
					  net_dhcpv6_state_name(state));
			zassert_equal(test_ctx.iface->config.dhcpv6.prefix_len,
				      test_prefix_len, "Invalid prefix len (state %s)",
				      net_dhcpv6_state_name(state));
			zassert_equal(test_ctx.iface->config.dhcpv6.sol_max_rt,
				      test_sol_max_rt, "Invalid SOL_MAX_RT value");
			zassert_equal(test_ctx.iface->config.dhcpv6.inf_max_rt,
				      test_inf_max_rt, "Invalid INF_MAX_RT value");

			break;
		default:
			zassert_equal(result, NET_DROP, "Should've drop the message");
			break;

		}

		net_pkt_unref(pkt);
	}
}

ZTEST(dhcpv6_tests, test_input_reply_rejects_unselected_server)
{
	enum net_verdict result;
	struct net_pkt *pkt;
	enum net_dhcpv6_state state;

	for (state = NET_DHCPV6_REQUESTING; state <= NET_DHCPV6_REBINDING; state++) {
		test_ctx.iface->config.dhcpv6.state = state;

		set_fake_server_duid(test_ctx.iface);
		clear_test_addr_on_iface(test_ctx.iface);

		pkt = test_dhcpv6_create_message(test_ctx.iface,
						 DHCPV6_MSG_TYPE_REPLY,
						 set_reply_options_other_server);
		zassert_not_null(pkt, "Failed to create pkt");

		result = net_ipv6_input(pkt);

		switch (state) {
		case NET_DHCPV6_REQUESTING:
		case NET_DHCPV6_RENEWING:
			zassert_equal(result, NET_DROP,
				      "Reply from unselected server accepted in state %s",
				      net_dhcpv6_state_name(state));
			break;
		case NET_DHCPV6_CONFIRMING:
		case NET_DHCPV6_REBINDING:
			zassert_equal(result, NET_OK,
				      "Reply from any server rejected in state %s",
				      net_dhcpv6_state_name(state));
			break;
		default:
			break;
		}

		net_pkt_unref(pkt);
	}
}

static int set_reply_options_fail_max_rt(struct net_if *iface, struct net_pkt *pkt,
					 enum dhcpv6_msg_type msg_type)
{
	int ret;

	ret = dhcpv6_add_option_clientid(pkt, &iface->config.dhcpv6.clientid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_serverid(pkt, &test_serverid);
	if (ret < 0) {
		return ret;
	}

	ret = dhcpv6_add_option_header(pkt, DHCPV6_OPTION_CODE_STATUS_CODE,
				       DHCPV6_OPTION_STATUS_CODE_HEADER_SIZE);
	if (ret < 0) {
		return ret;
	}

	ret = net_pkt_write_be16(pkt, DHCPV6_STATUS_NOT_ON_LINK);
	if (ret < 0) {
		return ret;
	}

	return add_max_rt_options(pkt);
}

/* RFC 8415, ch. 21.24/21.25: SOL_MAX_RT and INF_MAX_RT MUST be applied even
 * when the message carries a failure Status Code.
 */
ZTEST(dhcpv6_tests, test_input_reply_max_rt_on_failure)
{
	enum net_verdict result;
	struct net_pkt *pkt;

	/* Start from the defaults so a server-provided update is detectable.
	 * Use Information-requesting state: a failure Reply there is dropped
	 * without any outgoing message, keeping the test side-effect free.
	 */
	test_ctx.iface->config.dhcpv6.sol_max_rt = DHCPV6_SOL_MAX_RT;
	test_ctx.iface->config.dhcpv6.inf_max_rt = DHCPV6_INF_MAX_RT;
	test_ctx.iface->config.dhcpv6.state = NET_DHCPV6_INFO_REQUESTING;

	pkt = test_dhcpv6_create_message(test_ctx.iface, DHCPV6_MSG_TYPE_REPLY,
					 set_reply_options_fail_max_rt);
	zassert_not_null(pkt, "Failed to create pkt");

	result = net_ipv6_input(pkt);
	zassert_equal(result, NET_OK, "Message should've been processed");

	zassert_equal(test_ctx.iface->config.dhcpv6.sol_max_rt, test_sol_max_rt,
		      "SOL_MAX_RT not applied on failure Reply");
	zassert_equal(test_ctx.iface->config.dhcpv6.inf_max_rt, test_inf_max_rt,
		      "INF_MAX_RT not applied on failure Reply");

	net_pkt_unref(pkt);

	test_ctx.iface->config.dhcpv6.state = NET_DHCPV6_DISABLED;
}

static void test_solicit_expect_request_send_reply(struct net_if *iface,
						   struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_REQUEST);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_serverid(iface, pkt);
	verify_dhcpv6_ia_na(iface, pkt, NULL);
	verify_dhcpv6_ia_pd(iface, pkt, NULL, 0);

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_REQUESTING,
		      "Invalid state");

	/* Reply with Reply message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_REPLY,
					   set_reply_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_mem_equal(&test_ctx.iface->config.dhcpv6.addr,
			  &test_addr, sizeof(test_addr), "Invalid address");
	zassert_mem_equal(&test_ctx.iface->config.dhcpv6.prefix,
			  &test_prefix, sizeof(test_prefix), "Invalid prefix");
	zassert_equal(test_ctx.iface->config.dhcpv6.prefix_len,
		      test_prefix_len, "Invalid prefix len");

	k_sem_give(&test_ctx.exchange_complete_sem);
}

static void test_solicit_expect_solicit_send_advertise(struct net_if *iface,
						       struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_SOLICIT);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_ia_na(iface, pkt, NULL);
	verify_dhcpv6_ia_pd(iface, pkt, NULL, 0);

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_SOLICITING,
		      "Invalid state");
	zassert_equal(iface->config.dhcpv6.server_preference, -1,
		      "Invalid initial preference");

	/* Update next expected packet handler */
	set_dhcpv6_test_fn(test_solicit_expect_request_send_reply);

	/* Reply with Advertise message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_ADVERTISE,
					   set_advertise_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_SOLICITING,
		      "Invalid state");
	zassert_equal(iface->config.dhcpv6.server_preference, test_preference,
		      "Invalid initial preference");
	zassert_equal(test_serverid.length, iface->config.dhcpv6.serverid.length,
		      "Invalid Server ID length");
	zassert_mem_equal(&test_serverid.duid, &iface->config.dhcpv6.serverid.duid,
			  test_serverid.length, "Invalid Server ID value");
}

/* Verify that DHCPv6 client can handle standard exchange (Solicit/Request) */
ZTEST(dhcpv6_tests, test_solicit_exchange)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = true,
	};
	struct net_if_ipv6_prefix *prefix;
	struct net_if_addr *addr;
	int ret;

	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	set_dhcpv6_test_fn(test_solicit_expect_solicit_send_advertise);

	net_dhcpv6_start(test_ctx.iface, &params);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");

	addr = net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr);
	prefix = net_if_ipv6_prefix_lookup(test_ctx.iface, &test_prefix,
					   test_prefix_len);
	zassert_not_null(addr, "Address not configured on the interface");
	zassert_not_null(prefix, "Prefix not configured on the interface");
}

static void test_info_request_send_reply(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_INFORMATION_REQUEST);
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_no_serverid(iface, pkt);
	verify_dhcpv6_oro_inf_max_rt(iface, pkt);

	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_INFO_REQUESTING,
		      "Invalid state");

	set_dhcpv6_test_fn(NULL);

	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_REPLY,
					   set_info_reply_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_equal(iface->config.dhcpv6.inf_max_rt, test_inf_max_rt,
		      "Invalid INF_MAX_RT value");
	zassert_true(net_ipv6_addr_cmp(&iface->config.dhcpv6.addr,
				       net_ipv6_unspecified_address()),
		     "Address should not be configured");
	zassert_true(net_ipv6_addr_cmp(&iface->config.dhcpv6.prefix,
				       net_ipv6_unspecified_address()),
		     "Prefix should not be configured");

	/* Reply had no Information Refresh Time option, so the default applies
	 * and a refresh must be scheduled (not left running forever).
	 */
	zassert_equal(iface->config.dhcpv6.info_refresh_time,
		      DHCPV6_IRT_DEFAULT * MSEC_PER_SEC,
		      "Invalid information refresh time");
	zassert_not_equal(iface->config.dhcpv6.timeout, UINT64_MAX,
			  "Information refresh not scheduled");

	k_sem_give(&test_ctx.exchange_complete_sem);
}

ZTEST(dhcpv6_tests, test_info_request_exchange)
{
	struct net_dhcpv6_params params = { 0 };
	int ret;

	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	set_dhcpv6_test_fn(test_info_request_send_reply);

	net_dhcpv6_start(test_ctx.iface, &params);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");
}

static void expect_request_send_reply(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_REQUEST);
	set_dhcpv6_test_fn(NULL);

	/* Reply with Reply message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_REPLY,
					   set_reply_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	k_sem_give(&test_ctx.exchange_complete_sem);
}

static void expect_solicit_send_advertise(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_SOLICIT);
	set_dhcpv6_test_fn(expect_request_send_reply);

	/* Reply with Advertise message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_ADVERTISE,
					   set_advertise_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");
}

static void test_dhcpv6_start_and_enter_bound(struct net_dhcpv6_params *params)
{
	int ret;

	/* Set maximum preference to speed up the process. */
	test_preference = DHCPV6_MAX_SERVER_PREFERENCE;

	set_dhcpv6_test_fn(expect_solicit_send_advertise);
	net_dhcpv6_start(test_ctx.iface, params);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");
	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
}

static void test_confirm_expect_confirm_send_reply(struct net_if *iface,
						   struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_CONFIRM);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_ia_na(iface, pkt, &test_addr);

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_CONFIRMING,
		      "Invalid state");

	set_dhcpv6_test_fn(NULL);

	/* Reply with Advertise message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_REPLY,
					   set_reply_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_equal(test_serverid.length, iface->config.dhcpv6.serverid.length,
		      "Invalid Server ID length");
	zassert_mem_equal(&test_serverid.duid, &iface->config.dhcpv6.serverid.duid,
			  test_serverid.length, "Invalid Server ID value");

	k_sem_give(&test_ctx.exchange_complete_sem);
}

/* Verify that DHCPv6 client starts with Confirm when interface goes down and
 * up again (no prefix).
 */
ZTEST(dhcpv6_tests, test_confirm_exchange_after_iface_down)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = false,
	};
	struct net_if_addr *addr;
	uint64_t lease_expire;
	uint64_t lease_t1;
	uint64_t lease_t2;
	int ret;

	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	test_dhcpv6_start_and_enter_bound(&params);
	lease_expire = test_ctx.iface->config.dhcpv6.expire;
	lease_t1 = test_ctx.iface->config.dhcpv6.t1;
	lease_t2 = test_ctx.iface->config.dhcpv6.t2;
	set_dhcpv6_test_fn(test_confirm_expect_confirm_send_reply);

	net_if_down(test_ctx.iface);
	net_if_up(test_ctx.iface);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");

	addr = net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr);
	zassert_not_null(addr, "Address not configured on the interface");
	zassert_equal(test_ctx.iface->config.dhcpv6.expire, lease_expire,
		      "Confirm changed the lease expiration");
	zassert_equal(test_ctx.iface->config.dhcpv6.t1, lease_t1, "Confirm changed T1");
	zassert_equal(test_ctx.iface->config.dhcpv6.t2, lease_t2, "Confirm changed T2");
	zassert_equal(test_ctx.iface->config.dhcpv6.timeout, lease_t1, "Renew not scheduled at T1");
}

static void check_confirm_timeout_at_lease_expiration(uint64_t delay)
{
	struct net_if *iface = test_ctx.iface;
	struct net_if_dhcpv6 *dhcpv6 = &iface->config.dhcpv6;

	set_test_addr_on_iface(iface);
	dhcpv6->params.request_prefix = false;
	dhcpv6->expire = k_uptime_get() + DHCPV6_CNF_TIMEOUT / 2;
	dhcpv6_enter_state(iface, NET_DHCPV6_CONFIRMING);
	zassert_ok(k_sem_take(&test_ctx.tx_sem, K_SECONDS(1)), "Confirm was not sent");
	zassert_equal(dhcpv6->timeout, dhcpv6->expire, "Confirm timer exceeded lease");

	dhcpv6_manage_timers(iface, dhcpv6->expire + delay);
	zassert_ok(k_sem_take(&test_ctx.tx_sem, K_SECONDS(1)), "Solicit was not sent");
	zassert_equal(dhcpv6->state, NET_DHCPV6_SOLICITING, "Expired lease did not restart");
}

ZTEST(dhcpv6_tests, test_confirm_timeout_at_lease_expiration)
{
	check_confirm_timeout_at_lease_expiration(0);
}

ZTEST(dhcpv6_tests, test_confirm_timeout_after_lease_expiration)
{
	check_confirm_timeout_at_lease_expiration(1);
}

ZTEST(dhcpv6_tests, test_confirm_timeout_preserves_valid_lease)
{
	struct net_if *iface = test_ctx.iface;
	struct net_if_dhcpv6 *dhcpv6 = &iface->config.dhcpv6;
	uint64_t now = k_uptime_get();
	uint64_t expire = now + 4 * DHCPV6_CNF_MAX_RD;
	uint64_t t1 = now + 2 * DHCPV6_CNF_MAX_RD;
	uint64_t t2 = now + 3 * DHCPV6_CNF_MAX_RD;

	dhcpv6->addr = test_addr;
	zassert_not_null(net_if_ipv6_addr_add(iface, &test_addr, NET_ADDR_DHCP, 60));
	dhcpv6->params.request_addr = true;
	dhcpv6->params.request_prefix = false;
	dhcpv6->expire = expire;
	dhcpv6->t1 = t1;
	dhcpv6->t2 = t2;
	dhcpv6_enter_state(iface, NET_DHCPV6_CONFIRMING);
	zassert_ok(k_sem_take(&test_ctx.tx_sem, K_SECONDS(1)), "Confirm was not sent");
	dhcpv6_manage_timers(iface, dhcpv6->exchange_start + DHCPV6_CNF_MAX_RD);
	zassert_equal(dhcpv6->state, NET_DHCPV6_BOUND, "Valid lease was not retained");
	zassert_equal(dhcpv6->expire, expire, "Confirm changed lease expiration");
	zassert_equal(dhcpv6->t1, t1, "Confirm changed T1");
	zassert_equal(dhcpv6->t2, t2, "Confirm changed T2");
	zassert_equal(dhcpv6->timeout, t1, "Renew not scheduled at T1");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface, &test_addr));
	zassert_not_equal(k_sem_take(&test_ctx.tx_sem, K_NO_WAIT), 0,
			  "Confirm timeout sent an unexpected packet");
}

ZTEST(dhcpv6_tests, test_rebind_recovery_timeout_preserves_prefix_lease)
{
	struct net_if *iface = test_ctx.iface;
	struct net_if_dhcpv6 *dhcpv6 = &iface->config.dhcpv6;
	uint64_t now = k_uptime_get();
	uint64_t lease_expire = now + 4 * DHCPV6_CNF_MAX_RD;
	uint64_t recovery_deadline;

	dhcpv6->state = NET_DHCPV6_INIT;
	dhcpv6->prefix = test_prefix;
	dhcpv6->prefix_len = test_prefix_len;
	dhcpv6->t1 = now + 2 * DHCPV6_CNF_MAX_RD;
	dhcpv6->t2 = now + 3 * DHCPV6_CNF_MAX_RD;
	dhcpv6->expire = lease_expire;

	dhcpv6_manage_timers(iface, now);
	zassert_ok(k_sem_take(&test_ctx.tx_sem, K_SECONDS(1)), "Recovery Rebind was not sent");
	zassert_equal(dhcpv6->state, NET_DHCPV6_REBINDING, "Expected recovery Rebind");
	zassert_equal(dhcpv6->expire, lease_expire, "Recovery Rebind changed lease expiration");
	recovery_deadline = dhcpv6->exchange_start + DHCPV6_CNF_MAX_RD;
	zassert_true(dhcpv6->timeout < recovery_deadline, "Expected a Confirm-timed retry");

	dhcpv6_manage_timers(iface, recovery_deadline);
	zassert_equal(dhcpv6->state, NET_DHCPV6_BOUND, "Valid lease was not retained");
	zassert_equal(dhcpv6->timeout, dhcpv6->t1, "Renew not scheduled at T1");
	zassert_equal(dhcpv6->expire, lease_expire, "Recovery timeout changed lease expiration");
	zassert_equal(dhcpv6->prefix_len, test_prefix_len, "Delegated prefix was lost");
}

static void test_rebind_expect_rebind_send_reply(struct net_if *iface,
						 struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_REBIND);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_ia_na(iface, pkt, &test_addr);
	verify_dhcpv6_ia_pd(iface, pkt, &test_prefix, test_prefix_len);

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_REBINDING,
		      "Invalid state");

	set_dhcpv6_test_fn(NULL);

	/* Reply with Advertise message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_REPLY,
					   set_reply_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_equal(test_serverid.length, iface->config.dhcpv6.serverid.length,
		      "Invalid Server ID length");
	zassert_mem_equal(&test_serverid.duid, &iface->config.dhcpv6.serverid.duid,
			  test_serverid.length, "Invalid Server ID value");

	k_sem_give(&test_ctx.exchange_complete_sem);
}

/* Verify that DHCPv6 client starts with Rebind when interface goes down and
 * up again (w/ prefix).
 */
ZTEST(dhcpv6_tests, test_rebind_exchange_after_iface_down)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = true,
	};
	struct net_if_ipv6_prefix *prefix;
	struct net_if_addr *addr;
	int ret;

	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	test_dhcpv6_start_and_enter_bound(&params);
	set_dhcpv6_test_fn(test_rebind_expect_rebind_send_reply);

	net_if_down(test_ctx.iface);
	net_if_up(test_ctx.iface);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");

	addr = net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr);
	prefix = net_if_ipv6_prefix_lookup(test_ctx.iface, &test_prefix,
					   test_prefix_len);
	zassert_not_null(addr, "Address not configured on the interface");
	zassert_not_null(prefix, "Prefix not configured on the interface");
}

static void test_renew_expect_renew_send_reply(struct net_if *iface,
					       struct net_pkt *pkt)
{
	struct net_pkt *reply;
	int result;

	/* Verify header */
	verify_dhcpv6_header(iface, pkt, DHCPV6_MSG_TYPE_RENEW);

	/* Verify options */
	verify_dhcpv6_clientid(iface, pkt);
	verify_dhcpv6_serverid(iface, pkt);
	verify_dhcpv6_ia_na(iface, pkt, &test_addr);
	verify_dhcpv6_ia_pd(iface, pkt, &test_prefix, test_prefix_len);

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_RENEWING,
		      "Invalid state");

	set_dhcpv6_test_fn(NULL);

	/* Reply with Advertise message */
	reply = test_dhcpv6_create_message(test_ctx.iface,
					   DHCPV6_MSG_TYPE_REPLY,
					   set_reply_options);
	zassert_not_null(reply, "Failed to create pkt");

	result = net_ipv6_input(reply);
	zassert_equal(result, NET_OK, "Message should've been processed");

	/* Verify client state */
	zassert_equal(iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_equal(test_serverid.length, iface->config.dhcpv6.serverid.length,
		      "Invalid Server ID length");
	zassert_mem_equal(&test_serverid.duid, &iface->config.dhcpv6.serverid.duid,
			  test_serverid.length, "Invalid Server ID value");

	k_sem_give(&test_ctx.exchange_complete_sem);
}

/* Verify that DHCPv6 client proceeds with Renew when T1 timeout expires. */
ZTEST(dhcpv6_tests, test_renew_exchange_after_t1)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = true,
	};
	struct net_if_ipv6_prefix *prefix;
	struct net_if_addr *addr;
	int ret;

	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	test_dhcpv6_start_and_enter_bound(&params);
	set_dhcpv6_test_fn(test_renew_expect_renew_send_reply);

	/* Simulate T1 timeout */
	test_ctx.iface->config.dhcpv6.t1 = k_uptime_get();
	test_ctx.iface->config.dhcpv6.timeout = test_ctx.iface->config.dhcpv6.t1;
	dhcpv6_reschedule();

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");

	addr = net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr);
	prefix = net_if_ipv6_prefix_lookup(test_ctx.iface, &test_prefix,
					   test_prefix_len);
	zassert_not_null(addr, "Address not configured on the interface");
	zassert_not_null(prefix, "Prefix not configured on the interface");
}

/* Verify that DHCPv6 client proceeds with Rebind when T2 timeout expires. */
ZTEST(dhcpv6_tests, test_rebind_exchange_after_t2)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = true,
	};
	struct net_if_ipv6_prefix *prefix;
	struct net_if_addr *addr;
	int ret;

	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));

	test_dhcpv6_start_and_enter_bound(&params);
	set_dhcpv6_test_fn(NULL);

	/* Simulate T1 timeout */
	test_ctx.iface->config.dhcpv6.t1 = k_uptime_get();
	test_ctx.iface->config.dhcpv6.timeout = test_ctx.iface->config.dhcpv6.t1;
	dhcpv6_reschedule();

	/* Give a state machine a chance to run, we ignore Renew message. */
	k_msleep(10);

	set_dhcpv6_test_fn(test_rebind_expect_rebind_send_reply);

	/* Simulate T2 timeout */
	test_ctx.iface->config.dhcpv6.t2 = k_uptime_get();
	test_ctx.iface->config.dhcpv6.timeout = test_ctx.iface->config.dhcpv6.t2;
	dhcpv6_reschedule();

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");

	addr = net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr);
	prefix = net_if_ipv6_prefix_lookup(test_ctx.iface, &test_prefix,
					   test_prefix_len);
	zassert_not_null(addr, "Address not configured on the interface");
	zassert_not_null(prefix, "Prefix not configured on the interface");
}

static void test_send_ra(struct net_if *iface, uint8_t flags)
{
	struct net_icmpv6_ra_hdr ra_hdr = { .flags = flags };
	struct net_in6_addr *local_addr;
	struct net_in6_addr peer_addr;
	struct net_pkt *pkt;
	int ret;

	local_addr = net_if_ipv6_get_ll(iface, NET_ADDR_ANY_STATE);
	zassert_not_null(local_addr, "No link-local address");

	memcpy(&peer_addr, local_addr, sizeof(peer_addr));
	peer_addr.s6_addr[15] = ~peer_addr.s6_addr[15];

	pkt = net_pkt_alloc_with_buffer(iface, sizeof(struct net_icmp_hdr) + sizeof(ra_hdr),
					NET_AF_INET6, NET_IPPROTO_ICMPV6, K_FOREVER);
	zassert_not_null(pkt, "Failed to allocate pkt");

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	ret = net_ipv6_create(pkt, &peer_addr, local_addr);
	zassert_ok(ret, "Failed to create IPv6 header");
	ret = net_icmpv6_create(pkt, NET_ICMPV6_RA, 0);
	zassert_ok(ret, "Failed to create ICMPv6 header");
	ret = net_pkt_write(pkt, &ra_hdr, sizeof(ra_hdr));
	zassert_ok(ret, "Failed to write RA header");

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);
	net_pkt_cursor_init(pkt);

	ret = net_recv_data(iface, pkt);
	zassert_ok(ret, "Failed to receive RA");

	/* Let the RX path process the RA. */
	k_msleep(50);
}

static void test_ra_before(void)
{
	test_ctx.reset_dhcpv6 = true;
	memset(&test_ctx.iface->config.dhcpv6, 0,
	       sizeof(test_ctx.iface->config.dhcpv6));
}

/* Verify that Router Advertisement with O flag starts stateless DHCPv6. */
ZTEST(dhcpv6_tests, test_ra_other_flag_starts_stateless)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	set_dhcpv6_test_fn(test_info_request_send_reply);
	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");
	zassert_true(test_ctx.iface->config.dhcpv6.auto_started,
		     "Client should be marked as started by RA");
}

/* Verify that Router Advertisement with M flag starts stateful DHCPv6. */
ZTEST(dhcpv6_tests, test_ra_managed_flag_starts_stateful)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	/* Set maximum preference to speed up the process. */
	test_preference = DHCPV6_MAX_SERVER_PREFERENCE;

	set_dhcpv6_test_fn(expect_solicit_send_advertise);
	test_send_ra(test_ctx.iface,
		     NET_ICMPV6_RA_HDR_FLAG_MANAGED | NET_ICMPV6_RA_HDR_FLAG_OTHER);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");
	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_true(test_ctx.iface->config.dhcpv6.params.request_addr,
		     "Address should be requested");
	zassert_false(test_ctx.iface->config.dhcpv6.params.request_prefix,
		      "Prefix should not be requested");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			 "Address not configured on the interface");
}

/* Verify that a client started stateless by RA is upgraded to stateful when
 * a later RA sets the M flag, and is not downgraded when it is cleared.
 */
ZTEST(dhcpv6_tests, test_ra_managed_flag_upgrades_stateless)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	set_dhcpv6_test_fn(test_info_request_send_reply);
	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Stateless exchange not completed in required time");
	zassert_false(test_ctx.iface->config.dhcpv6.params.request_addr,
		      "Address should not be requested");

	/* Set maximum preference to speed up the process. */
	test_preference = DHCPV6_MAX_SERVER_PREFERENCE;

	set_dhcpv6_test_fn(expect_solicit_send_advertise);
	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_MANAGED);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Stateful exchange not completed in required time");
	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_true(test_ctx.iface->config.dhcpv6.params.request_addr,
		     "Address should be requested");
	zassert_true(test_ctx.iface->config.dhcpv6.auto_started,
		     "Client should be marked as started by RA");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			 "Address not configured on the interface");

	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Stateful client should keep running");
	zassert_true(test_ctx.iface->config.dhcpv6.params.request_addr,
		     "Stateful client should not be downgraded");
}

static void test_ra_start_stateful(void)
{
	int ret;

	test_ra_before();

	/* Set maximum preference to speed up the process. */
	test_preference = DHCPV6_MAX_SERVER_PREFERENCE;

	set_dhcpv6_test_fn(expect_solicit_send_advertise);
	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_MANAGED);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Stateful exchange not completed in required time");
	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Invalid state");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			 "Address not configured on the interface");
}

static void test_ra_start_stateful_then_clear_m(uint8_t new_flags)
{
	test_ra_start_stateful();

	test_send_ra(test_ctx.iface, new_flags);
	zassert_true(test_ctx.iface->config.dhcpv6.params.request_addr,
		     "Stateful client should keep running while the lease is valid");
}

static void test_expire_lease(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	test_ctx.iface->config.dhcpv6.state = NET_DHCPV6_REBINDING;
	test_ctx.iface->config.dhcpv6.expire = k_uptime_get();
	test_ctx.iface->config.dhcpv6.timeout = k_uptime_get();
	dhcpv6_reschedule();
	k_mutex_unlock(&lock);
}

/* Verify that a stateful client started by RA follows the latest RA once its
 * lease expires: O flag only, run in stateless mode.
 */
ZTEST(dhcpv6_tests, test_ra_lease_expiry_falls_back_to_stateless)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_start_stateful_then_clear_m(NET_ICMPV6_RA_HDR_FLAG_OTHER);

	set_dhcpv6_test_fn(test_info_request_send_reply);
	test_expire_lease();

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Stateless exchange not completed in required time");
	zassert_false(test_ctx.iface->config.dhcpv6.params.request_addr,
		      "Address should not be requested");
	zassert_true(test_ctx.iface->config.dhcpv6.auto_started,
		     "Client should be marked as started by RA");
	zassert_is_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			"Expired address should be removed");
}

/* Verify that a stateful client started by RA follows the latest RA once its
 * lease expires: no M/O flags, stop.
 */
ZTEST(dhcpv6_tests, test_ra_lease_expiry_stops_without_flags)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_start_stateful_then_clear_m(0);

	test_expire_lease();
	k_msleep(50);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "DHCPv6 should be stopped");
	zassert_false(test_ctx.iface->config.dhcpv6.auto_start_disabled,
		      "Automatic start should remain enabled");
	zassert_is_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			"Expired address should be removed");
}

/* Verify that Router Advertisement without M/O flags does not start DHCPv6. */
ZTEST(dhcpv6_tests, test_ra_no_flags_no_start)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	test_send_ra(test_ctx.iface, 0);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "DHCPv6 should not be started");
}

/* Verify that explicit stop disables the automatic start. */
ZTEST(dhcpv6_tests, test_ra_no_start_after_stop)
{
	struct net_dhcpv6_params params = { 0 };
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	net_dhcpv6_stop(test_ctx.iface);
	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "DHCPv6 should not be started after explicit stop");

	/* Explicit start enables it again. */
	set_dhcpv6_test_fn(test_info_request_send_reply);
	net_dhcpv6_start(test_ctx.iface, &params);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");
	zassert_false(test_ctx.iface->config.dhcpv6.auto_started,
		      "Client should not be marked as started by RA");
}

/* Verify that explicit start replaces the client started by RA. */
ZTEST(dhcpv6_tests, test_ra_explicit_start_replaces_auto)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = true,
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);
	zassert_not_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
			  "DHCPv6 should be started by RA");

	test_dhcpv6_start_and_enter_bound(&params);
	zassert_false(test_ctx.iface->config.dhcpv6.auto_started,
		      "Client should not be marked as started by RA");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			 "Address not configured on the interface");
}

/* Verify that the client started by RA stops when the interface goes down,
 * and is started again by the next RA.
 */
ZTEST(dhcpv6_tests, test_ra_auto_stops_on_iface_down)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_before();

	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);
	zassert_not_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
			  "DHCPv6 should be started by RA");

	ret = net_if_down(test_ctx.iface);
	zassert_ok(ret, "Failed to bring iface down");
	k_msleep(50);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "DHCPv6 should be stopped");

	ret = net_if_up(test_ctx.iface);
	zassert_ok(ret, "Failed to bring iface up");
	k_msleep(50);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "DHCPv6 should wait for RA");

	set_dhcpv6_test_fn(test_info_request_send_reply);
	test_send_ra(test_ctx.iface, NET_ICMPV6_RA_HDR_FLAG_OTHER);

	ret = k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(3));
	zassert_ok(ret, "Exchange not completed in required time");
}

/* Verify that the stateful client started by RA removes its leased address
 * when the interface goes down.
 */
ZTEST(dhcpv6_tests, test_ra_auto_stop_removes_lease)
{
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_start_stateful();

	ret = net_if_down(test_ctx.iface);
	zassert_ok(ret, "Failed to bring iface down");
	k_msleep(50);

	zassert_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "DHCPv6 should be stopped");
	zassert_is_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			"Leased address should be removed");

	ret = net_if_up(test_ctx.iface);
	zassert_ok(ret, "Failed to bring iface up");
	k_msleep(50);
}

/* The client may have moved on to soliciting, with a new transaction ID and
 * no server, by the time the Decline is sent, so it is compared with the
 * values of the declined lease.
 */
static void expect_decline(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_dhcpv6_duid_storage duid;
	uint8_t type;

	(void)net_pkt_skip(pkt, NET_IPV6UDPH_LEN);
	zassert_ok(net_pkt_read_u8(pkt, &type), "DHCPv6 header incomplete (type)");
	zassert_equal(type, DHCPV6_MSG_TYPE_DECLINE, "Invalid message type");
	zassert_ok(net_pkt_skip(pkt, DHCPV6_TID_SIZE), "DHCPv6 header incomplete (tid)");

	verify_dhcpv6_clientid(iface, pkt);

	zassert_ok(dhcpv6_find_serverid(pkt, &duid), "Missing Server ID option");
	zassert_equal(duid.length, test_serverid.length, "Invalid Server ID length");
	zassert_mem_equal(&duid.duid, &test_serverid.duid, duid.length,
			  "Invalid Server ID value");

	verify_dhcpv6_ia_na(iface, pkt, &test_addr);

	set_dhcpv6_test_fn(NULL);
	k_sem_give(&test_ctx.exchange_complete_sem);
}

/* A DAD failure on the leased address makes the client decline it, remove it
 * from the interface and solicit again, RFC 8415 ch. 18.2.8.
 */
ZTEST(dhcpv6_tests, test_decline_on_dad_failure)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = false,
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_DECLINE_ON_DAD_FAILURE);

	test_ctx.reset_dhcpv6 = true;
	test_dhcpv6_start_and_enter_bound(&params);

	set_dhcpv6_test_fn(expect_decline);
	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_DAD_FAILED, test_ctx.iface,
					&test_addr, sizeof(test_addr));

	zassert_ok(k_sem_take(&test_ctx.exchange_complete_sem, K_SECONDS(1)),
		   "Decline not sent");
	zexpect_true(WAIT_FOR(test_ctx.iface->config.dhcpv6.state == NET_DHCPV6_SOLICITING,
			      USEC_PER_SEC, k_msleep(1)),
		     "Client in state %s after the decline",
		     net_dhcpv6_state_name(test_ctx.iface->config.dhcpv6.state));
	zexpect_is_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			"Declined address still on the interface");
}

static uint8_t test_sent_msg_count;

static void count_sent_message(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	test_sent_msg_count++;
}

/* A DAD failure on any other address leaves the lease alone. */
ZTEST(dhcpv6_tests, test_no_decline_on_dad_failure_of_other_addr)
{
	static const struct net_in6_addr other_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
							    0, 0, 0, 0, 0, 0, 0, 0x99 } } };
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = false,
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_DECLINE_ON_DAD_FAILURE);

	test_ctx.reset_dhcpv6 = true;
	test_dhcpv6_start_and_enter_bound(&params);

	test_sent_msg_count = 0U;
	set_dhcpv6_test_fn(count_sent_message);
	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_DAD_FAILED, test_ctx.iface,
					&other_addr, sizeof(other_addr));
	k_msleep(100);

	zexpect_equal(test_sent_msg_count, 0U, "Client sent a message");
	zexpect_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_BOUND,
		      "Client in state %s",
		      net_dhcpv6_state_name(test_ctx.iface->config.dhcpv6.state));
	zexpect_not_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			 "Leased address removed");
}

static K_SEM_DEFINE(if_down_entered, 0, 1);
static K_SEM_DEFINE(if_down_release, 0, 1);
static bool hold_if_down;

/* Holds the thread raising the interface down event inside the event
 * delivery, after the network stack has taken its locks for it.
 */
static void if_down_hold_cb(uint64_t mgmt_event, struct net_if *iface, void *info,
			    size_t info_length, void *user_data)
{
	ARG_UNUSED(mgmt_event);
	ARG_UNUSED(iface);
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	if (!hold_if_down) {
		return;
	}

	hold_if_down = false;
	k_sem_give(&if_down_entered);
	(void)k_sem_take(&if_down_release, K_SECONDS(5));
}

/* Sorted ahead of the handlers of the network stack. */
NET_MGMT_REGISTER_EVENT_HANDLER(a_if_down_hold, NET_EVENT_IF_DOWN, if_down_hold_cb, NULL);

static void dhcp_stop_cb(uint64_t mgmt_event, struct net_if *iface, void *info,
			 size_t info_length, void *user_data)
{
	ARG_UNUSED(mgmt_event);
	ARG_UNUSED(iface);
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);
}

/* An application listening to the client's own events. */
NET_MGMT_REGISTER_EVENT_HANDLER(dhcp_stop_listener, NET_EVENT_IPV6_DHCP_STOP, dhcp_stop_cb,
				NULL);

#define LOCK_ORDER_STACK_SIZE 2048

static K_THREAD_STACK_DEFINE(if_down_stack, LOCK_ORDER_STACK_SIZE);
static K_THREAD_STACK_DEFINE(dhcp_stop_stack, LOCK_ORDER_STACK_SIZE);
static struct k_thread if_down_thread;
static struct k_thread dhcp_stop_thread;

static void if_down_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)net_if_down(p1);
}

static void dhcp_stop_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	net_dhcpv6_stop(p1);
}

/* An interface down event delivered in the thread raising it while another
 * thread stops the client, which raises an event of its own, must not leave
 * the two threads waiting for each other.
 */
ZTEST(dhcpv6_tests, test_if_down_while_stopping_does_not_deadlock)
{
	struct net_dhcpv6_params params = {
		.request_addr = true,
		.request_prefix = false,
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_MGMT_EVENT_DIRECT);

	test_dhcpv6_start_and_enter_bound(&params);

	hold_if_down = true;

	k_thread_create(&if_down_thread, if_down_stack, K_THREAD_STACK_SIZEOF(if_down_stack),
			if_down_entry, test_ctx.iface, NULL, NULL, K_PRIO_PREEMPT(1), 0,
			K_NO_WAIT);
	zassert_ok(k_sem_take(&if_down_entered, K_SECONDS(1)),
		   "Interface down event not delivered");

	k_thread_create(&dhcp_stop_thread, dhcp_stop_stack, K_THREAD_STACK_SIZEOF(dhcp_stop_stack),
			dhcp_stop_entry, test_ctx.iface, NULL, NULL, K_PRIO_PREEMPT(1), 0,
			K_NO_WAIT);

	/* Let the stop run as far as it gets. */
	k_sleep(K_MSEC(100));
	k_sem_give(&if_down_release);

	zassert_ok(k_thread_join(&dhcp_stop_thread, K_SECONDS(2)),
		   "Stopping the client did not complete");
	zassert_ok(k_thread_join(&if_down_thread, K_SECONDS(2)),
		   "Bringing the interface down did not complete");

	zexpect_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "Client in state %s after stop",
		      net_dhcpv6_state_name(test_ctx.iface->config.dhcpv6.state));

	zassert_ok(net_if_up(test_ctx.iface), "Failed to bring iface up");
}

/* An interface down event the client has not acted on yet when the client is
 * restarted was raised first, so a lease of a client started by a Router
 * Advertisement is still removed.
 */
ZTEST(dhcpv6_tests, test_restart_before_if_down_handled)
{
	bool if_down_pending;
	int ret;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_MGMT_EVENT_DIRECT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_start_stateful();

	/* Keeps the event work from running before the restart. */
	k_sched_lock();
	ret = net_if_down(test_ctx.iface);
	if_down_pending = (test_ctx.iface->config.dhcpv6.pending_events &
			   DHCPV6_EVENT_IF_DOWN) != 0U;
	net_dhcpv6_restart(test_ctx.iface);
	k_sched_unlock();

	zassert_ok(ret, "Failed to bring iface down");
	zassert_true(if_down_pending, "Interface down event acted on before the restart");
	k_msleep(50);

	zexpect_is_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			"Leased address kept after the restart");

	zassert_ok(net_if_up(test_ctx.iface), "Failed to bring iface up");
	k_msleep(50);
}

/* The client acts on an interface going down and coming back up the same
 * way whether the event work runs between the two events or after both: a
 * client started by a Router Advertisement stops and removes its lease.
 */
ZTEST(dhcpv6_tests, test_if_down_up_before_events_handled)
{
	uint8_t pending;
	int ret_down;
	int ret_up;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_MGMT_EVENT_DIRECT);
	Z_TEST_SKIP_IFNDEF(CONFIG_NET_DHCPV6_START_ON_RA);
	test_ra_start_stateful();

	/* Keeps the event work from running between the two events. */
	k_sched_lock();
	ret_down = net_if_down(test_ctx.iface);
	ret_up = net_if_up(test_ctx.iface);
	pending = test_ctx.iface->config.dhcpv6.pending_events;
	k_sched_unlock();

	zassert_ok(ret_down, "Failed to bring iface down");
	zassert_ok(ret_up, "Failed to bring iface up");
	zassert_equal(pending, DHCPV6_EVENT_IF_DOWN | DHCPV6_EVENT_IF_UP,
		      "Events pending 0x%02x", pending);
	k_msleep(50);

	zexpect_equal(test_ctx.iface->config.dhcpv6.state, NET_DHCPV6_DISABLED,
		      "Client in state %s",
		      net_dhcpv6_state_name(test_ctx.iface->config.dhcpv6.state));
	zexpect_is_null(net_if_ipv6_addr_lookup_by_iface(test_ctx.iface, &test_addr),
			"Leased address kept");
}

ZTEST_SUITE(dhcpv6_tests, NULL, dhcpv6_tests_setup, dhcpv6_tests_before,
	    dhcpv6_tests_after, NULL);
