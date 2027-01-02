/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_LEVEL LOG_LEVEL_DBG
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(mdns_resp_test);

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <ipv6.h>

#include <zephyr/net/dns_sd.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/mdns_responder.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/udp.h>
#include <zephyr/ztest.h>

#include "dns_pack.h"
#include "dns_internal.h"

#define NULL_CHAR_SIZE 1
#define EXT_RECORDS_NUM 3
#define MAX_RESP_PKTS 8
#define MAX_TXT_SIZE 128
#define RESPONSE_TIMEOUT (K_MSEC(250))

struct service_info {
	bool used;
	char instance[DNS_SD_INSTANCE_MAX_SIZE + NULL_CHAR_SIZE];
	char service[DNS_SD_SERVICE_MAX_SIZE + NULL_CHAR_SIZE];
	char proto[DNS_SD_PROTO_SIZE + NULL_CHAR_SIZE];
	char domain[DNS_SD_DOMAIN_MAX_SIZE + NULL_CHAR_SIZE];
	char text[MAX_TXT_SIZE];
	uint16_t port;
	struct dns_sd_rec *record;
};

static struct net_if *iface1;

static struct net_if_test {
	uint8_t idx; /* not used for anything, just a dummy value */
	uint8_t mac_addr[sizeof(struct net_eth_addr)];
	struct net_linkaddr ll_addr;
} net_iface1_data;

static const uint8_t ipv6_hdr_start[] = {
0x60, 0x05, 0xe7, 0x00
};

static const uint8_t ipv6_hdr_rest[] = {
0x11, 0xff, 0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x9f, 0x74, 0x88,
0x9c, 0x1b, 0x44, 0x72, 0x39, 0xff, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfb
};

static const uint8_t dns_sd_service_enumeration_query[] = {
0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09,
0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73, 0x07, 0x5f, 0x64, 0x6e,
0x73, 0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63,
0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01
};

static const uint8_t service_enum_start[] = {
0x00, 0x00, 0x84, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x09,
0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73, 0x07, 0x5f, 0x64, 0x6e,
0x73, 0x2d, 0x73, 0x64, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63,
0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x00, 0x00, 0x11, 0x94
};

static const uint8_t payload_bar_udp_local[] = {
0x00, 0x0c, 0x04, 0x5f, 0x62, 0x61, 0x72, 0x04, 0x5f, 0x75, 0x64, 0x70, 0xc0,
0x23
};

static const uint8_t payload_custom_tcp_local[] = {
0x00, 0x0f, 0x07, 0x5f, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x04,
0x5f, 0x74, 0x63, 0x70, 0xc0, 0x23
};

static const uint8_t payload_foo_tcp_local[] = {
0x00, 0x0c, 0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x74, 0x63, 0x70, 0xc0,
0x23
};

static const uint8_t payload_foo_udp_local[] = {
0x00, 0x0c, 0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0xc0,
0x23
};

static uint8_t mdns_server_ipv6_addr[] = {
0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb
};

static struct net_in6_addr ll_addr = {{{
0xfe, 0x80, 0x43, 0xb8, 0, 0, 0, 0, 0x9f, 0x74, 0x88, 0x9c, 0x1b, 0x44, 0x72, 0x39
}}};

static struct net_in6_addr sender_ll_addr = {{{
0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0x9f, 0x74, 0x88, 0x9c, 0x1b, 0x44, 0x72, 0x39
}}};

static struct net_in6_addr extra_addr = { { { 0x20, 0x01, 0x0d, 0xb8, 1, 0, 0, 0,
					      0, 0, 0, 0, 0, 0, 0, 0x1 } } };

/* 169.254.12.3: link-local (RFC 6762 4), and octets of one, two and three digits */
static const uint8_t ipv4_rev_name[] = {
	1, '3', 2, '1', '2', 3, '2', '5', '4', 3, '1', '6', '9',
	7, 'i', 'n', '-', 'a', 'd', 'd', 'r', 4, 'a', 'r', 'p', 'a', 0,
};

/* 169.254.12.4 is not on any interface */
static const uint8_t ipv4_other_rev_name[] = {
	1, '4', 2, '1', '2', 3, '2', '5', '4', 3, '1', '6', '9',
	7, 'i', 'n', '-', 'a', 'd', 'd', 'r', 4, 'a', 'r', 'p', 'a', 0,
};

static const struct net_in_addr extra_addr4 = { { { 169, 254, 12, 3 } } };

static bool test_started;
static struct k_sem wait_data;
static struct net_pkt *response_pkts[MAX_RESP_PKTS];
static size_t responses_count;

/* Count of IGMP membership reports for 224.0.0.251 seen leaving the interface.
 * This lets us verify that a fresh report is actually put on the wire on
 * recovery (an IGMP-snooping switch needs it), not just that the local maddr
 * is flagged as joined.
 */
static int igmp_report_count;
static struct service_info services[EXT_RECORDS_NUM];
static struct dns_sd_rec records[EXT_RECORDS_NUM];

/*
 * Multi-homed mDNS test topology
 *
 *   iface1 (default route)
 *   iface2 (query ingress)
 *
 * A/AAAA answers must come from iface2 (per-socket BINDTODEVICE), not from
 * net_if_ipv6_select_src_iface() toward the querier.
 */
static struct net_in6_addr mh_iface2_gua = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
					    0x28, 0x61, 0x82, 0x56, 0x28, 0x61, 0x82, 0x56 } } };
						/* 2001:db8::2861:8256:2861:8256 */
static struct net_in6_addr mh_iface2_ll = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
					    0, 0, 0, 0, 0, 0, 0, 0x2 } } }; /* fe80::2 */
static struct net_in6_addr mh_querier_ll = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
					      0, 0, 0, 0, 0, 0, 0, 0x99 } } }; /* fe80::99 */
static struct net_in6_addr mh_iface1_prefix = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0, 0, 0, 0, 0, 0, 0, 0 } } };
						    /* 2001:db8::/64 */
static struct net_in6_addr mh_iface2_prefix = { { { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
						    0x28, 0x61, 0x82, 0x56, 0, 0, 0, 0 } } };
						    /* 2001:db8:0:2861:8256::/96 */

/* Capture the first mDNS response pkt while mh_capture_active (see sender_iface). */
static bool mh_capture_active;
static K_SEM_DEFINE(mh_response_sem, 0, 1);
static struct net_pkt *mh_response_pkt;

static void mh_reset_capture(void)
{
	mh_capture_active = false;

	if (mh_response_pkt != NULL) {
		net_pkt_unref(mh_response_pkt);
		mh_response_pkt = NULL;
	}

	while (k_sem_take(&mh_response_sem, K_NO_WAIT) == 0) {
		/* NOP */
	}
}

static bool mh_mdns_udp_pkt(struct net_pkt *pkt)
{
	struct net_udp_hdr *udp;

	if (!IS_ENABLED(CONFIG_NET_UDP) || net_pkt_family(pkt) != NET_AF_INET6) {
		return false;
	}

	udp = net_udp_get_hdr(pkt, NULL);

	return udp != NULL &&
	       (net_ntohs(udp->src_port) == 5353U || net_ntohs(udp->dst_port) == 5353U);
}

static uint8_t *net_iface_get_mac(const struct device *dev)
{
	struct net_if_test *data = dev->data;

	if (data->mac_addr[2] == 0x00) {
		/* 00-00-5E-00-53-xx Documentation RFC 7042 */
		data->mac_addr[0] = 0x00;
		data->mac_addr[1] = 0x00;
		data->mac_addr[2] = 0x5E;
		data->mac_addr[3] = 0x00;
		data->mac_addr[4] = 0x53;
		data->mac_addr[5] = 0x01;
	}

	memcpy(data->ll_addr.addr, data->mac_addr, sizeof(data->mac_addr));
	data->ll_addr.len = 6U;

	return data->mac_addr;
}

static void net_iface_init(struct net_if *iface)
{
	uint8_t *mac = net_iface_get_mac(net_if_get_device(iface));

	net_if_set_link_addr(iface, mac, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

static int sender_iface(const struct device *dev, struct net_pkt *pkt)
{
	struct net_ipv6_hdr *hdr;

	if (!pkt->buffer) {
		return -ENODATA;
	}

	if (test_started && net_pkt_family(pkt) == NET_AF_INET) {
		struct net_ipv4_hdr *ip4 = NET_IPV4_HDR(pkt);

		/* Count outgoing IGMP membership reports (the mDNS responder
		 * only joins 224.0.0.251 here, so any IGMP report is for it).
		 */
		if (ip4->proto == NET_IPPROTO_IGMP) {
			igmp_report_count++;
		}

		return 0;
	}

	if (test_started) {
		hdr = NET_IPV6_HDR(pkt);

		/* Answers to a query from port 5353 go to the group; an answer
		 * to a one-off lookup goes back to the querier alone, so both
		 * destinations have to be picked up here.
		 */
		if (net_ipv6_addr_cmp_raw(hdr->dst, mdns_server_ipv6_addr) ||
		    net_ipv6_addr_cmp_raw(hdr->dst, (const uint8_t *)&sender_ll_addr)) {
			/* Multi-homed test: grab the outgoing mDNS response separately. */
			if (mh_capture_active && mh_response_pkt == NULL &&
			    mh_mdns_udp_pkt(pkt)) {
				net_pkt_ref(pkt);
				mh_response_pkt = pkt;
				k_sem_give(&mh_response_sem);
			} else if (responses_count < MAX_RESP_PKTS) {
				net_pkt_ref(pkt);
				response_pkts[responses_count++] = pkt;
				k_sem_give(&wait_data);
			}
		}
	}

	return 0;
}

static DEVICE_API(dummy, net_iface_api) = {
	.iface_api.init = net_iface_init,
	.send = sender_iface,
};

#define _ETH_L2_LAYER DUMMY_L2
#define _ETH_L2_CTX_TYPE NET_L2_GET_CTX_TYPE(DUMMY_L2)

NET_DEVICE_INIT_INSTANCE(net_iface1_test,
			 "iface1",
			 iface1,
			 NULL,
			 NULL,
			 &net_iface1_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

/* A second interface is used to check that the responder recovers its mDNS
 * multicast groups on interfaces other than the first one. This exercises the
 * interface handling that used to index a per-interface array with a value
 * derived from the interface index.
 */
static struct net_if_test net_iface2_data;

static void net_iface_init2(struct net_if *iface)
{
	struct net_if_test *data = net_if_get_device(iface)->data;

	/* Give the second interface a distinct link address. */
	data->mac_addr[0] = 0x00;
	data->mac_addr[1] = 0x00;
	data->mac_addr[2] = 0x5E;
	data->mac_addr[3] = 0x00;
	data->mac_addr[4] = 0x53;
	data->mac_addr[5] = 0x02;

	net_if_set_link_addr(iface, data->mac_addr, sizeof(struct net_eth_addr),
			     NET_LINK_ETHERNET);
	net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
}

static DEVICE_API(dummy, net_iface_api2) = {
	.iface_api.init = net_iface_init2,
	.send = sender_iface,
};

NET_DEVICE_INIT_INSTANCE(net_iface2_test,
			 "iface2",
			 iface2,
			 NULL,
			 NULL,
			 &net_iface2_data,
			 NULL,
			 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			 &net_iface_api2,
			 _ETH_L2_LAYER,
			 _ETH_L2_CTX_TYPE,
			 127);

static void *test_setup(void)
{
	struct net_if_addr *ifaddr;
	int idx;

	memset(response_pkts, 0, sizeof(response_pkts));
	memset(services, 0, sizeof(services));
	memset(records, 0, sizeof(records));

	/* Cross assign records and buffers to entries for allocation */
	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		services[i].record = &records[i];

		records[i].instance = services[i].instance;
		records[i].service = services[i].service;
		records[i].proto = services[i].proto;
		records[i].domain = services[i].domain;
		records[i].text = services[i].text;
		records[i].port = &services[i].port;
	}

	/* The semaphore is there to wait the data to be received. */
	k_sem_init(&wait_data, 0, UINT_MAX);

	iface1 = net_if_get_by_index(1);

	zassert_not_null(iface1, "Iface1 is NULL");

	((struct net_if_test *) net_if_get_device(iface1)->data)->idx =
		net_if_get_by_iface(iface1);

	idx = net_if_get_by_iface(iface1);
	zassert_equal(idx, 1, "Invalid index iface1");

	zassert_not_null(iface1, "Interface 1");

	ifaddr = net_if_ipv6_addr_add(iface1, &ll_addr,
				      NET_ADDR_MANUAL, 0);

	net_ipv6_nbr_add(iface1, &sender_ll_addr, net_if_get_link_addr(iface1), false,
			 NET_IPV6_NBR_STATE_STATIC);

	zassert_not_null(ifaddr, "Failed to add LL-addr");

	/* we need to set the addresses preferred */
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface1, &extra_addr,
				      NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Failed to add second addr");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_if_up(iface1);

	return NULL;
}

static void free_service(struct service_info *service)
{
	service->used = false;
	service->instance[0] = '\0';
	service->service[0] = '\0';
	service->proto[0] = '\0';
	service->domain[0] = '\0';
	service->port = 0;

}

static void free_ext_record(struct dns_sd_rec *rec)
{
	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		if (services[i].record == rec) {
			free_service(&services[i]);
			return;
		}
	}
}

extern void mdns_test_reset_rate_limit(void);
extern void mdns_test_fail_next_send(void);

static void before(void *d)
{
	ARG_UNUSED(d);

	/* Tests send the same queries: each starts with no answer sent */
	mdns_test_reset_rate_limit();

	/* Re-register every time: a test may unregister the records */
	zassert_ok(mdns_responder_set_ext_records(records, EXT_RECORDS_NUM),
		   "Failed to register the external records");

	responses_count = 0;
	test_started = true;
}

static void cleanup(void *d)
{
	ARG_UNUSED(d);

	test_started = false;

	for (size_t i = 0; i < responses_count; ++i) {
		if (response_pkts[i]) {
			net_pkt_unref(response_pkts[i]);
			response_pkts[i] = NULL;
		}
	}

	(void)net_if_ipv4_addr_rm(iface1, &extra_addr4);

	/* Clear semaphore counter */
	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
		/* NOP */
	}

	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		if (services[i].used) {
			free_service(&services[i]);
		}
	}

	mh_reset_capture();
}

static void check_ptr_resp(struct net_pkt *pkt, const uint8_t *exp_name, size_t exp_name_len)
{
	/* zephyr.local */
	static const uint8_t zephyr_local[] = {
		6, 'z', 'e', 'p', 'h', 'y', 'r', 5, 'l', 'o', 'c', 'a', 'l', 0,
	};
	struct dns_header resp_header;
	struct dns_rr resp_record;
	uint8_t name[128];
	uint8_t rdata[sizeof(zephyr_local)];

	zassert_true(exp_name_len <= sizeof(name), "Name too long");

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zexpect_equal(net_ntohs(resp_header.ancount), 1, "Invalid answer count");

	zassert_ok(net_pkt_read(pkt, name, exp_name_len), "net_pkt read failed");
	zexpect_mem_equal(name, exp_name, exp_name_len, "Wrong answer name");

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zexpect_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_PTR, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(zephyr_local), "Invalid rdlength");

	zassert_ok(net_pkt_read(pkt, rdata, sizeof(rdata)), "net_pkt read failed");
	zexpect_mem_equal(rdata, zephyr_local, sizeof(zephyr_local), "Wrong host name");
}

/* A query from port 5353 is one multicast DNS responder talking to another; a
 * query from anywhere else is a one-off lookup, which RFC 6762 6.7 answers
 * differently. Tests that care say which they are sending.
 */
static void send_msg_from_port(const uint8_t *data, size_t len, uint16_t src_port)
{
	struct net_pkt *pkt;
	int res;

	pkt = net_pkt_alloc_with_buffer(iface1, NET_IPV6UDPH_LEN + len, NET_AF_UNSPEC,
					0, K_FOREVER);
	zassert_not_null(pkt, "PKT is null");

	res = net_pkt_write(pkt, ipv6_hdr_start, sizeof(ipv6_hdr_start));
	zassert_equal(res, 0, "pkt write for header start failed");

	res = net_pkt_write_be16(pkt, len + NET_UDPH_LEN);
	zassert_equal(res, 0, "pkt write for header length failed");

	res = net_pkt_write(pkt, ipv6_hdr_rest, sizeof(ipv6_hdr_rest));
	zassert_equal(res, 0, "pkt write for rest of the header failed");

	res = net_pkt_write_be16(pkt, src_port);
	zassert_equal(res, 0, "pkt write for UDP src port failed");

	res = net_pkt_write_be16(pkt, 5353);
	zassert_equal(res, 0, "pkt write for UDP dst port failed");

	res = net_pkt_write_be16(pkt, len + NET_UDPH_LEN);
	zassert_equal(res, 0, "pkt write for UDP length failed");

	/* to simplify testing checking of UDP checksum is disabled in prj.conf */
	res = net_pkt_write_be16(pkt, 0);
	zassert_equal(res, 0, "net_pkt_write_be16() for UDP checksum failed");

	res = net_pkt_write(pkt, data, len);
	zassert_equal(res, 0, "net_pkt_write() for data failed");

	res = net_recv_data(iface1, pkt);
	zassert_equal(res, 0, "net_recv_data() failed");
}

static void send_msg(const uint8_t *data, size_t len)
{
	send_msg_from_port(data, len, 5353);
}

static struct dns_sd_rec *alloc_ext_record(const char *instance, const char *service,
					   const char *proto, const char *domain, uint8_t *txt,
					   size_t txt_len, uint16_t port)
{
	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		if (!services[i].used) {
			services[i].used = true;

			strcpy(services[i].instance, instance);
			strcpy(services[i].service, service);
			strcpy(services[i].proto, proto);
			strcpy(services[i].domain, domain);

			if (txt && txt_len) {
				memcpy(services[i].text, txt, txt_len);
			}

			services[i].port = net_htons(port);
			services[i].record->text_size = txt_len;

			return services[i].record;
		}
	}

	return NULL;
}

static void check_service_type_enum_resp(struct net_pkt *pkt, const uint8_t *payload, size_t len)
{
	int res;

	net_pkt_cursor_init(pkt);

	net_pkt_set_overwrite(pkt, true);
	net_pkt_skip(pkt, NET_IPV6UDPH_LEN);

	res = net_buf_data_match(pkt->cursor.buf, pkt->cursor.pos - pkt->cursor.buf->data,
				 service_enum_start, sizeof(service_enum_start));

	zassert_equal(res, sizeof(service_enum_start),
		      "mDNS content beginning does not match");

	net_pkt_skip(pkt, sizeof(service_enum_start));

	res = net_pkt_get_len(pkt) - net_pkt_get_current_offset(pkt);
	zassert_equal(res, len, "Remaining packet's length does match payload's length");

	res = net_buf_data_match(pkt->cursor.buf, pkt->cursor.pos - pkt->cursor.buf->data, payload,
				 len);
	zassert_equal(res, len, "Payload does not match");
}

/* mDNS responder can advertise only ports that are bound - reuse its own port */
DNS_SD_REGISTER_UDP_SERVICE(foo, "zephyr", "_foo", "local", DNS_SD_EMPTY_TXT, 5353);

ZTEST(test_mdns_responder, test_external_records)
{
	int res;
	struct dns_sd_rec *records[EXT_RECORDS_NUM];

	records[0] = alloc_ext_record("test_rec", "_custom", "_tcp", "local", NULL, 0, 5353);
	zassert_not_null(records[0], "Failed to alloc the record");

	records[1] = alloc_ext_record("foo", "_bar", "_udp", "local", NULL, 0, 5353);
	zassert_not_null(records[1], "Failed to alloc the record");

	records[2] = alloc_ext_record("bar", "_foo", "_tcp", "local", NULL, 0, 5353);
	zassert_not_null(records[2], "Failed to alloc the record");

	/* Request service type enumeration */
	send_msg(dns_sd_service_enumeration_query, sizeof(dns_sd_service_enumeration_query));

	/* Expect 4 packets */
	for (int i = 0; i < 4; ++i) {
		res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
		zassert_equal(res, 0, "Did not receive a response number %d", i + 1);
	}

	/* Responder always starts with statically allocated services */
	check_service_type_enum_resp(response_pkts[0], payload_foo_udp_local,
				     sizeof(payload_foo_udp_local));

	/* Responder iterates through external records backwards so check responses in LIFO seq. */
	check_service_type_enum_resp(response_pkts[1], payload_foo_tcp_local,
				     sizeof(payload_foo_tcp_local));
	check_service_type_enum_resp(response_pkts[2], payload_bar_udp_local,
				     sizeof(payload_bar_udp_local));
	check_service_type_enum_resp(response_pkts[3], payload_custom_tcp_local,
				     sizeof(payload_custom_tcp_local));

	/* Remove record from the middle */
	free_ext_record(records[1]);

	/* Repeat service type enumeration: the records that stay are answered
	 * again only once the answers sent less than a second ago are forgotten
	 */
	mdns_test_reset_rate_limit();
	send_msg(dns_sd_service_enumeration_query, sizeof(dns_sd_service_enumeration_query));

	/* Expect 3 packets */
	for (int i = 0; i < 3; ++i) {
		res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
		zassert_equal(res, 0, "Did not receive a response number %d", i + 1);
	}

	/* Repeat checks without the removed record */
	check_service_type_enum_resp(response_pkts[4], payload_foo_udp_local,
				     sizeof(payload_foo_udp_local));
	check_service_type_enum_resp(response_pkts[5], payload_foo_tcp_local,
				     sizeof(payload_foo_tcp_local));
	check_service_type_enum_resp(response_pkts[6], payload_custom_tcp_local,
				     sizeof(payload_custom_tcp_local));
}

/* NULL with a zero count unregisters the external records, so only the
 * statically registered services are enumerated afterwards.
 */
ZTEST(test_mdns_responder, test_external_records_clear)
{
	int res;

	zassert_not_null(alloc_ext_record("bar", "_foo", "_tcp", "local", NULL, 0, 5353),
			 "Failed to alloc the record");

	zassert_equal(mdns_responder_set_ext_records(NULL, 1), -EINVAL,
		      "NULL records with a non-zero count must be rejected");
	zassert_equal(mdns_responder_set_ext_records(records, 0), -EINVAL,
		      "Zero count with non-NULL records must be rejected");

	zassert_ok(mdns_responder_set_ext_records(NULL, 0),
		   "Failed to unregister the external records");

	send_msg(dns_sd_service_enumeration_query, sizeof(dns_sd_service_enumeration_query));

	/* Expect the static service only */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response");

	check_service_type_enum_resp(response_pkts[0], payload_foo_udp_local,
				     sizeof(payload_foo_udp_local));

	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_equal(res, -EAGAIN, "Unexpected response after unregistering the records");

	/* Registering again brings the external record back */
	zassert_ok(mdns_responder_set_ext_records(records, EXT_RECORDS_NUM),
		   "Failed to register the external records");

	/* The static service was answered less than a second ago */
	mdns_test_reset_rate_limit();

	send_msg(dns_sd_service_enumeration_query, sizeof(dns_sd_service_enumeration_query));

	for (int i = 0; i < 2; ++i) {
		res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
		zassert_ok(res, "Did not receive a response number %d", i + 1);
	}

	check_service_type_enum_resp(response_pkts[1], payload_foo_udp_local,
				     sizeof(payload_foo_udp_local));
	check_service_type_enum_resp(response_pkts[2], payload_foo_tcp_local,
				     sizeof(payload_foo_tcp_local));
}

struct ext_record_walk {
	const struct dns_sd_rec *seen[EXT_RECORDS_NUM + 1];
	int count;
};

static void collect_ext_record(const struct dns_sd_rec *record, void *user_data)
{
	struct ext_record_walk *walk = user_data;

	if ((size_t)walk->count < ARRAY_SIZE(walk->seen)) {
		walk->seen[walk->count] = record;
	}

	walk->count++;
}

/* mdns_responder_foreach_ext_record() visits every registered record once, in
 * the order of the array, and none once they are unregistered.
 */
ZTEST(test_mdns_responder, test_foreach_ext_record)
{
	struct ext_record_walk walk = {0};

	zassert_equal(mdns_responder_foreach_ext_record(NULL, &walk), -EINVAL,
		      "A NULL callback must be rejected");

	zassert_equal(mdns_responder_foreach_ext_record(collect_ext_record, &walk), EXT_RECORDS_NUM,
		      "Wrong number of records reported");
	zassert_equal(walk.count, EXT_RECORDS_NUM, "Callback not called once per record");

	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		zassert_equal_ptr(walk.seen[i], &records[i], "Record %d out of order", i);
	}

	zassert_ok(mdns_responder_set_ext_records(NULL, 0),
		   "Failed to unregister the external records");

	walk = (struct ext_record_walk){0};

	zassert_equal(mdns_responder_foreach_ext_record(collect_ext_record, &walk), 0,
		      "Records reported after unregistering them");
	zassert_equal(walk.count, 0, "Callback called with no records registered");
}

struct ext_record_replace_walk {
	struct ext_record_walk walk;
	bool replaced;
};

static void replace_ext_records(const struct dns_sd_rec *record, void *user_data)
{
	struct ext_record_replace_walk *replace = user_data;

	collect_ext_record(record, &replace->walk);

	if (!replace->replaced) {
		replace->replaced = true;
		zassert_ok(mdns_responder_set_ext_records(&records[EXT_RECORDS_NUM - 1], 1),
			   "Failed to replace the external records from the callback");
	}
}

/* A callback that replaces the records despite the documentation (the lock is
 * recursive, so it doesn't deadlock) leaves the walk on the array it started
 * with, and the next walk sees the new one.
 */
ZTEST(test_mdns_responder, test_foreach_ext_record_replaced_by_callback)
{
	struct ext_record_replace_walk replace = {0};
	struct ext_record_walk walk = {0};

	zassert_equal(mdns_responder_foreach_ext_record(replace_ext_records, &replace),
		      EXT_RECORDS_NUM, "Wrong number of records reported");
	zassert_equal(replace.walk.count, EXT_RECORDS_NUM, "Callback not called once per record");

	for (int i = 0; i < EXT_RECORDS_NUM; ++i) {
		zassert_equal_ptr(replace.walk.seen[i], &records[i],
				  "Record %d not from the array the walk started with", i);
	}

	zassert_equal(mdns_responder_foreach_ext_record(collect_ext_record, &walk), 1,
		      "Wrong number of records after the replacement");
	zassert_equal_ptr(walk.seen[0], &records[EXT_RECORDS_NUM - 1],
			  "The replacement isn't the registered array");
}

static void skip_labels(struct net_pkt *pkt)
{
	uint8_t label_len;

	while (true) {
		zassert_ok(net_pkt_read_u8(pkt, &label_len), "net_pkt read failed");
		if (label_len == 0) {
			break;
		}

		if ((label_len & NS_CMPRSFLGS) == NS_CMPRSFLGS) {
			zassert_ok(net_pkt_skip(pkt, 1), "net_pkt skip failed");
			break;
		}

		zassert_ok(net_pkt_skip(pkt, label_len), "net_pkt skip failed");
	}
}

static void validate_label(struct net_pkt *pkt, const char *label, bool last)
{
	uint8_t temp_buf[32];
	uint8_t label_len;

	zassert_ok(net_pkt_read_u8(pkt, &label_len), "net_pkt read failed");
	zassert_equal(label_len, strlen(label), "Invalid label");

	zassert_ok(net_pkt_read(pkt, &temp_buf, label_len), "net_pkt read failed");
	zassert_mem_equal(temp_buf, label, label_len);

	if (last) {
		zassert_ok(net_pkt_read_u8(pkt, &label_len), "net_pkt read failed");
		zassert_equal(label_len, 0, "Invalid label");
	}
}

static void check_basic_query_resp(struct net_pkt *pkt)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	struct net_in6_addr resp_addr[2];

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	/* Jump to DNS payload */
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	/* Header */
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 2, "Invalid record count");

	validate_label(pkt, "zephyr", false);
	validate_label(pkt, "local", true);

	/* First AAAA record */
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[0], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Second AAAA record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[1], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Verify both addresses belong to the network interface. */
	zassert_false(net_ipv6_addr_cmp(&resp_addr[0], &resp_addr[1]), "Got same address twice");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[0]),
			 "Address 1 not found");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[1]),
			 "Address 2 not found");
}

ZTEST(test_mdns_responder, test_basic_query)
{
	static uint8_t zephyr_local_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* AAAA record */
		0x00, 0x1c, 0x00, 0x01
	};
	int res;

	/* Send basic mDNS query for zephyr.local */
	send_msg(zephyr_local_query, sizeof(zephyr_local_query));

	/* Expect response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response");

	check_basic_query_resp(response_pkts[0]);
}

ZTEST(test_mdns_responder, test_ptr_to_domain)
{
	static uint8_t zephyr_local_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* PTR record */
		0x00, 0x0c, 0x00, 0x01
	};
	int res;

	/* Send PTR mDNS query for zephyr.local */
	send_msg(zephyr_local_query, sizeof(zephyr_local_query));

	/* Expect no response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_not_ok(res, "Spurious response");
}

static void check_ipv6_ptr_query_resp(uint8_t *exp_queried_record, struct net_pkt *pkt)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;

	/* zephyr.local */
	const uint8_t zephyr_local[] = {0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
					0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00};
	uint8_t actual_response[sizeof(zephyr_local)];
	uint8_t actual_queried_record[74];

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	/* Jump to DNS payload */
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	/* Header */
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid record count");
	zassert_ok(net_pkt_read(pkt, actual_queried_record, sizeof(actual_queried_record)),
		   "net_pkt read failed");

	zassert_mem_equal(actual_queried_record, exp_queried_record, sizeof(actual_queried_record),
			  "Wrong answer received");

	/* PTR record */
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_PTR, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(zephyr_local), "Invalid record len");
	zassert_ok(net_pkt_read(pkt, actual_response, sizeof(zephyr_local)), "net_pkt read failed");
	zassert_mem_equal(actual_response, zephyr_local, sizeof(zephyr_local), "Wrong hostname");
}

ZTEST(test_mdns_responder, test_ipv6_ptr_query)
{
	static const char hex[] = "0123456789abcdef";
	const size_t ptr_offset = 12;
	static uint8_t ipv6_ptr_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,

		/* Reverse IPv6 address (32 nibble labels) */
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,

		/* ip6.arpa */
		0x03, 0x69, 0x70, 0x36, 0x04, 0x61, 0x72, 0x70, 0x61, 0x00,

		/* PTR, IN */
		0x00, 0x0c, 0x00, 0x01};
	size_t offset = ptr_offset;
	int res;

	/* Construct reversed IPv6 address from extra_addr */
	for (int i = 15; i >= 0; i--) {
		uint8_t byte = extra_addr.s6_addr[i];

		ipv6_ptr_query[offset + 1] = hex[byte & 0x0f];
		offset += 2;

		ipv6_ptr_query[offset + 1] = hex[byte >> 4];
		offset += 2;
	}

	/* Send IPv6 reverse DNS PTR query */
	send_msg(ipv6_ptr_query, sizeof(ipv6_ptr_query));

	/* Expect response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response");

	check_ipv6_ptr_query_resp(&ipv6_ptr_query[ptr_offset], response_pkts[0]);
}

ZTEST(test_mdns_responder, test_ipv6_aaaa_query)
{
	static const char hex[] = "0123456789abcdef";
	const size_t ptr_offset = 12;
	static uint8_t ipv6_ptr_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,

		/* Reverse IPv6 address (32 nibble labels) */
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
		0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,

		/* ip6.arpa */
		0x03, 0x69, 0x70, 0x36, 0x04, 0x61, 0x72, 0x70, 0x61, 0x00,

		/* AAAA, IN */
		0x00, 0x1c, 0x00, 0x01};
	size_t offset = ptr_offset;
	int res;

	/* Construct reversed IPv6 address from extra_addr */
	for (int i = 15; i >= 0; i--) {
		uint8_t byte = extra_addr.s6_addr[i];

		ipv6_ptr_query[offset + 1] = hex[byte & 0x0f];
		offset += 2;

		ipv6_ptr_query[offset + 1] = hex[byte >> 4];
		offset += 2;
	}

	/* Send IPv6 reverse DNS AAAA query */
	send_msg(ipv6_ptr_query, sizeof(ipv6_ptr_query));

	/* Expect no response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_not_ok(res, "Spurious response");
}

/* RFC 6762 6.7: a query that did not come from port 5353 is a one-off lookup,
 * and the answer to it has to be one a conventional resolver understands. It
 * repeats the identifier and the question, leaves the cache flush bit clear,
 * and carries a short time to live, because whatever caches it is not a
 * multicast DNS cache.
 */
ZTEST(test_mdns_responder, test_legacy_unicast_query)
{
	static const uint16_t query_id = 0x1234;
	static uint8_t zephyr_local_query[] = {
		/* Header, with an identifier the answer has to repeat */
		0x12, 0x34, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* AAAA record */
		0x00, 0x1c, 0x00, 0x01
	};
	struct dns_header resp_header;
	struct dns_rr resp_record;
	uint16_t qtype;
	uint16_t qclass;
	struct net_pkt *pkt;

	/* Anything other than 5353 makes this a one-off lookup */
	send_msg_from_port(zephyr_local_query, sizeof(zephyr_local_query), 45678);

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");

	pkt = response_pkts[0];
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.id), query_id,
		      "Answer carries id 0x%04x, the query used 0x%04x",
		      net_ntohs(resp_header.id), query_id);
	zassert_equal(net_ntohs(resp_header.qdcount), 1,
		      "Answer does not repeat the question");
	zassert_true(net_ntohs(resp_header.ancount) >= 1, "Answer carries no records");

	/* The repeated question */
	validate_label(pkt, "zephyr", false);
	validate_label(pkt, "local", true);
	zassert_ok(net_pkt_read_be16(pkt, &qtype), "net_pkt read failed");
	zassert_equal(qtype, DNS_RR_TYPE_AAAA, "Repeated question has the wrong type");
	zassert_ok(net_pkt_read_be16(pkt, &qclass), "net_pkt read failed");
	zassert_equal(qclass, DNS_CLASS_IN, "Repeated question has the wrong class");

	/* The first answer, which names the question rather than repeating it */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.class_), DNS_CLASS_IN,
		      "Answer class is 0x%04x; the cache flush bit does not belong here",
		      net_ntohs(resp_record.class_));
	zassert_true(net_ntohl(resp_record.ttl) <= 10,
		     "Answer TTL is %u, which is too long to hand to a cache that "
		     "knows nothing of multicast DNS", net_ntohl(resp_record.ttl));
}

/* RFC 6762 6.7 and 10.2: an answer to a legacy unicast query for a DNS-SD name
 * repeats the query's identifier and question, and none of its records carries
 * the cache flush bit or lives longer than ten seconds, just as for the
 * hostname. The query's question is its bytes after the header.
 */
static void check_legacy_dns_sd_resp(const uint8_t *query, size_t query_len, uint16_t ancount,
				     uint16_t arcount)
{
	const size_t question_len = query_len - sizeof(struct dns_header);
	struct dns_header resp_header;
	struct dns_rr resp_record;
	uint8_t question[64];
	struct net_pkt *pkt;

	zassert_true(question_len <= sizeof(question), "Question too long for the test");

	send_msg_from_port(query, query_len, 45678);
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");

	pkt = response_pkts[0];
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_mem_equal(&resp_header.id, query, sizeof(resp_header.id),
			  "Answer does not repeat the identifier");
	zassert_equal(net_ntohs(resp_header.qdcount), 1, "Answer does not repeat the question");
	zassert_equal(net_ntohs(resp_header.ancount), ancount, "Invalid answer count");
	zassert_equal(net_ntohs(resp_header.arcount), arcount, "Invalid additional record count");

	zassert_ok(net_pkt_read(pkt, question, question_len), "net_pkt read failed");
	zassert_mem_equal(question, &query[sizeof(resp_header)], question_len,
			  "Repeated question differs from the query's");

	for (int i = 0; i < ancount + arcount; i++) {
		skip_labels(pkt);
		zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)),
			   "net_pkt read failed");
		zassert_equal(net_ntohs(resp_record.class_), DNS_CLASS_IN,
			      "Record %d of type %u has class 0x%04x", i,
			      net_ntohs(resp_record.type), net_ntohs(resp_record.class_));
		zassert_true(net_ntohl(resp_record.ttl) <= 10, "Record %d of type %u has TTL %u", i,
			     net_ntohs(resp_record.type), net_ntohl(resp_record.ttl));
		zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)),
			   "net_pkt skip failed");
	}
}

ZTEST(test_mdns_responder, test_legacy_dns_sd_ptr_query)
{
	static const uint8_t query[] = {
		/* Header, with an identifier the answer has to repeat */
		0x51, 0x7e, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* _foo._udp.local */
		0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c,
		0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* PTR record */
		0x00, 0x0c, 0x00, 0x01,
	};

	/* PTR, with TXT, SRV and two AAAA as additional records */
	check_legacy_dns_sd_resp(query, sizeof(query), 1U, 4U);
}

ZTEST(test_mdns_responder, test_legacy_dns_sd_srv_query)
{
	static const uint8_t query[] = {
		/* Header, with an identifier the answer has to repeat */
		0x51, 0x7f, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr._foo._udp.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* SRV record */
		0x00, 0x21, 0x00, 0x01,
	};

	/* SRV, with two AAAA as additional records */
	check_legacy_dns_sd_resp(query, sizeof(query), 1U, 2U);
}

ZTEST(test_mdns_responder, test_legacy_dns_sd_txt_query)
{
	static const uint8_t query[] = {
		/* Header, with an identifier the answer has to repeat */
		0x51, 0x80, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr._foo._udp.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* TXT record */
		0x00, 0x10, 0x00, 0x01,
	};

	check_legacy_dns_sd_resp(query, sizeof(query), 1U, 0U);
}

ZTEST(test_mdns_responder, test_legacy_dns_sd_service_type_enum)
{
	static const uint8_t query[] = {
		/* Header, with an identifier the answer has to repeat */
		0x51, 0x81, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* _services._dns-sd._udp.local */
		0x09, 0x5f, 0x73, 0x65, 0x72, 0x76, 0x69, 0x63, 0x65, 0x73,
		0x07, 0x5f, 0x64, 0x6e, 0x73, 0x2d, 0x73, 0x64,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* PTR record */
		0x00, 0x0c, 0x00, 0x01,
	};

	/* The first service type, one answer per packet */
	check_legacy_dns_sd_resp(query, sizeof(query), 1U, 0U);
}

/* zephyr.local, AAAA */
static const uint8_t rate_limit_query[] = {
	/* Header */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* zephyr.local */
	0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
	/* AAAA record */
	0x00, 0x1c, 0x00, 0x01
};

/* _foo._udp.local, PTR */
static const uint8_t rate_limit_other_query[] = {
	/* Header */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* _foo._udp.local */
	0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c,
	0x6f, 0x63, 0x61, 0x6c, 0x00,
	/* PTR record */
	0x00, 0x0c, 0x00, 0x01
};

/* RFC 6762 section 6: an answer is multicast on an interface at most once a
 * second, so a query asked again within the second, here or by another host,
 * gets no second copy; a different question still gets its answer.
 */
ZTEST(test_mdns_responder, test_rate_limit_multicast_answer)
{
	int res;

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "First query not answered");

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	if (CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE > 0) {
		zassert_equal(res, -EAGAIN, "Same answer multicast twice within a second");
	} else {
		zassert_ok(res, "Without the limit, every query is answered");
	}

	send_msg(rate_limit_other_query, sizeof(rate_limit_other_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Another question not answered");

	/* More than a second after the first answer, with the two waits above */
	k_sleep(K_MSEC(1000));

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT),
		   "Query not answered again after a second");
}

/* The answer to a legacy query goes back to the querier alone, which saw no
 * earlier answer: the limit doesn't apply to it.
 */
ZTEST(test_mdns_responder, test_rate_limit_spares_legacy_queries)
{
	for (int i = 0; i < 2; i++) {
		send_msg_from_port(rate_limit_query, sizeof(rate_limit_query), 45678);
		zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Legacy query %d not answered",
			   i + 1);
	}
}

/* A probe for zephyr.local: a query with records in its authority section */
static const uint8_t rate_limit_probe[] = {
	/* Header, NSCOUNT = 1 */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
	/* zephyr.local */
	0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
	/* AAAA record, unicast response (a real probe asks for ANY,
	 * which the responder doesn't answer)
	 */
	0x00, 0x1c, 0x80, 0x01,
	/* Authority: zephyr.local (a pointer to the question), AAAA, the
	 * address the prober wants
	 */
	0xc0, 0x0c, 0x00, 0x1c, 0x00, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00, 0x10,
	0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x99,
};

/* RFC 6762 section 6: an answer to a probe (a query with records in its
 * authority section) defends a name, and may be multicast 250 ms after the
 * same answer, not a second. It counts as multicast like any other.
 */
ZTEST(test_mdns_responder, test_rate_limit_probe_answer)
{
	const bool limited = CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE > 0;
	int res;

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Query not answered");

	send_msg(rate_limit_probe, sizeof(rate_limit_probe));
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	if (limited) {
		zassert_equal(res, -EAGAIN, "Probe answered within 250 ms of the same answer");
	} else {
		zassert_ok(res, "Without the limit, every probe is answered");
	}

	/* More than 250 ms after the answer, with the wait above */
	k_sleep(K_MSEC(50));

	send_msg(rate_limit_probe, sizeof(rate_limit_probe));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Probe not answered after 250 ms");

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	if (limited) {
		zassert_equal(res, -EAGAIN, "Query answered within a second of the probe's answer");
	} else {
		zassert_ok(res, "Without the limit, every query is answered");
	}
}

/* An answer whose send fails doesn't count as multicast, and doesn't erase
 * the same answer's earlier multicast either: here a probe's answer, allowed
 * 250 ms after the query's, fails, and the query's answer still holds back the
 * next copy of the query for the rest of its second.
 */
ZTEST(test_mdns_responder, test_rate_limit_failed_send)
{
	const bool limited = CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE > 0;
	int res;

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Query not answered");

	/* More than 250 ms after the answer, so the probe's answer is allowed */
	k_sleep(K_MSEC(300));

	mdns_test_fail_next_send();
	send_msg(rate_limit_probe, sizeof(rate_limit_probe));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "The probe's answer went out although its send failed");

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	if (limited) {
		zassert_equal(res, -EAGAIN,
			      "Query answered within a second of the first answer, which the "
			      "failed send erased");
	} else {
		zassert_ok(res, "Without the limit, every query is answered");
	}

	/* More than a second after the first answer, with the waits above */
	k_sleep(K_MSEC(300));

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT),
		   "Query not answered again after a second");
}

/* In a table of one entry, an answer that finds no entry of its own evicts the
 * only one. If its send fails, the evicted answer is remembered again, and the
 * failed one leaves nothing behind.
 */
ZTEST(test_mdns_responder, test_rate_limit_failed_send_evicts)
{
	if (CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE != 1) {
		ztest_test_skip();
	}

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Query not answered");

	mdns_test_fail_next_send();
	send_msg(rate_limit_other_query, sizeof(rate_limit_other_query));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "The other answer went out although its send failed");

	send_msg(rate_limit_query, sizeof(rate_limit_query));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "Query answered again within a second: the failed send erased the "
		      "answer it evicted");

	send_msg(rate_limit_other_query, sizeof(rate_limit_other_query));
	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT),
		   "Other question not answered after its failed send");
}

static void check_basic_dns_sd_query_resp(struct net_pkt *pkt)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	struct net_in6_addr resp_addr[2];

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	/* Jump to DNS payload */
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	/* Header */
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid record count");
	zassert_equal(net_ntohs(resp_header.arcount), 4, "Invalid record count");

	validate_label(pkt, "_foo", false);
	validate_label(pkt, "_udp", false);
	validate_label(pkt, "local", true);

	/* PTR answer record */
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_PTR, "Invalid record type");
	zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)), "net_pkt skip failed");

	/* TXT additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_TXT, "Invalid record type");
	zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)), "net_pkt skip failed");

	/* SRV additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_SRV, "Invalid record type");
	zassert_ok(net_pkt_skip(pkt, net_ntohs(resp_record.rdlength)), "net_pkt skip failed");

	/* First AAAA additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[0], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Second AAAA additional record */
	skip_labels(pkt);
	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA, "Invalid record type");
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
		      "Invalid record len");
	zassert_ok(net_pkt_read(pkt, &resp_addr[1], sizeof(struct net_in6_addr)),
		   "net_pkt read failed");

	/* Verify both addresses belong to the network interface. */
	zassert_false(net_ipv6_addr_cmp(&resp_addr[0], &resp_addr[1]), "Got same address twice");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[0]),
			 "Address 1 not found");
	zassert_not_null(net_if_ipv6_addr_lookup_by_iface(iface1, &resp_addr[1]),
			 "Address 2 not found");
}

ZTEST(test_mdns_responder, test_basic_dns_sd_query)
{
	static uint8_t dns_sd_query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* _foo._udp.local */
		0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c,
		0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* PTR record */
		0x00, 0x0c, 0x00, 0x01
	};
	int res;

	/* Send basic DNS SD query  */
	send_msg(dns_sd_query, sizeof(dns_sd_query));

	/* Expect response */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response");

	check_basic_dns_sd_query_resp(response_pkts[0]);
}

static void check_direct_dns_sd_query_resp(struct net_pkt *pkt, enum dns_rr_type qtype,
					   uint16_t additional_count)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid answer count");
	zassert_equal(net_ntohs(resp_header.arcount), additional_count,
		      "Invalid additional record count");

	validate_label(pkt, "zephyr", false);
	validate_label(pkt, "_foo", false);
	validate_label(pkt, "_udp", false);
	validate_label(pkt, "local", true);

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), qtype, "Invalid record type");
}

ZTEST(test_mdns_responder, test_direct_dns_sd_srv_query)
{
	static const uint8_t query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr._foo._udp.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* SRV record */
		0x00, 0x21, 0x00, 0x01,
	};

	send_msg(query, sizeof(query));

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive an SRV response");
	check_direct_dns_sd_query_resp(response_pkts[0], DNS_RR_TYPE_SRV, 2U);
}

ZTEST(test_mdns_responder, test_direct_dns_sd_txt_query)
{
	static const uint8_t query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr._foo._udp.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72,
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* TXT record */
		0x00, 0x10, 0x00, 0x01,
	};

	send_msg(query, sizeof(query));

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a TXT response");
	check_direct_dns_sd_query_resp(response_pkts[0], DNS_RR_TYPE_TXT, 0U);
}

ZTEST(test_mdns_responder, test_service_type_srv_txt_queries_have_no_response)
{
	uint8_t query[] = {
		/* Header */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* _foo._udp.local */
		0x04, 0x5f, 0x66, 0x6f, 0x6f,
		0x04, 0x5f, 0x75, 0x64, 0x70,
		0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* SRV record, IN class */
		0x00, 0x21, 0x00, 0x01,
	};

	send_msg(query, sizeof(query));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "Unexpected SRV response for a service type");

	query[sizeof(query) - 3] = 0x10;
	send_msg(query, sizeof(query));
	zassert_equal(k_sem_take(&wait_data, RESPONSE_TIMEOUT), -EAGAIN,
		      "Unexpected TXT response for a service type");
}

/* Verify a PTR answer's name is exactly service.proto.domain (three labels,
 * uncompressed) -- used to confirm which service a response packet answers.
 */
static void check_ptr_answer_name(struct net_pkt *pkt, const char *service, const char *proto,
				  const char *domain)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_true(net_ntohs(resp_header.ancount) >= 1, "Invalid record count");

	validate_label(pkt, service, false);
	validate_label(pkt, proto, false);
	validate_label(pkt, domain, true);

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_PTR, "Invalid record type");
}

/* Regression test: avahi and other real-world clients batch several PTR
 * questions into one mDNS packet, and every question after the first uses DNS
 * name compression (RFC 1035 4.1.4) to reference an earlier question's labels
 * instead of spelling them out again. send_sd_response() used to always parse
 * from the start of the whole message (dns_sd_query_extract()), so it only
 * ever matched Question #1 and had no compression-pointer support at all --
 * anything after the first question was silently never answered. This sends a
 * 2-question packet where Question #2 ("_zephyr._tcp.local") points its
 * trailing "local" label back at Question #1's ("_foo._udp.local"), and
 * expects a distinct, correct answer for *both* questions.
 */
ZTEST(test_mdns_responder, test_multi_question_compressed_dns_sd_query)
{
	static uint8_t multi_question_query[] = {
		/* Header, QDCOUNT = 2 */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* Question 1: _foo._udp.local, PTR */
		0x04, 0x5f, 0x66, 0x6f, 0x6f, 0x04, 0x5f, 0x75, 0x64, 0x70, 0x05, 0x6c, 0x6f, 0x63,
		0x61, 0x6c, 0x00, 0x00, 0x0c, 0x00, 0x01,
		/* Question 2: _zephyr._tcp, then a compression pointer (0xC0 0x16) back
		 * to the "local" label inside Question 1 (byte offset 22 from the start
		 * of the message, i.e. right after the DNS header), PTR
		 */
		0x07, 0x5f, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x04, 0x5f, 0x74, 0x63, 0x70, 0xc0,
		0x16, 0x00, 0x0c, 0x00, 0x01};
	int res;

	/* Question 2 targets a second service, registered as an external record
	 * here (rather than a compile-time DNS_SD_REGISTER_*_SERVICE) so it's
	 * scoped to this test and doesn't shift the statically-registered service
	 * count that test_external_records' service-type-enumeration checks rely on.
	 */
	zassert_not_null(alloc_ext_record("zephyr", "_zephyr", "_tcp", "local", NULL, 0, 5353),
			 "Failed to alloc the record");

	send_msg(multi_question_query, sizeof(multi_question_query));

	/* Expect two separate response packets, one per question. */
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response to Question 1");
	res = k_sem_take(&wait_data, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive a response to Question 2 (the compressed one)");

	zassert_equal(responses_count, 2, "Expected exactly 2 responses, got %zu", responses_count);

	check_ptr_answer_name(response_pkts[0], "_foo", "_udp", "local");
	check_ptr_answer_name(response_pkts[1], "_zephyr", "_tcp", "local");
}

/* Basic mDNS query for zephyr.local (AAAA), used to probe whether the
 * responder is currently reachable.
 */
static const uint8_t recovery_probe_query[] = {
	/* Header */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	/* zephyr.local */
	0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
	/* AAAA record */
	0x00, 0x1c, 0x00, 0x01
};

/* Send a zephyr.local query and tell whether the responder answered. The
 * query is sent to the ff02::fb multicast address, so it is only delivered to
 * the responder's socket if the interface is still a member of that group.
 */
static bool responder_answers_query(void)
{
	/* Start from a clean slate so we only observe the response to the
	 * query we are about to send.
	 */
	responses_count = 0;
	while (k_sem_take(&wait_data, K_NO_WAIT) == 0) {
		/* drain stale responses */
	}

	/* The same query again within a second would get no answer */
	mdns_test_reset_rate_limit();

	send_msg(recovery_probe_query, sizeof(recovery_probe_query));

	return k_sem_take(&wait_data, RESPONSE_TIMEOUT) == 0;
}

/* Regression test for GitHub issue #112266: the mDNS responder must keep
 * answering queries after the network interface goes down and comes back up
 * (e.g. Ethernet cable removed and reattached). Bringing the interface down
 * makes the stack leave the ff02::fb multicast group; if the responder does
 * not rejoin it when the interface comes back up, subsequent queries are
 * dropped at the IPv6 input as "packet for unjoined multicast address".
 */
ZTEST(test_mdns_responder, test_recovery_after_iface_down_up)
{
	zassert_true(responder_answers_query(),
		     "Responder did not answer before the link went down");

	/* Simulate the Ethernet cable being removed and reattached. */
	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");

	/* Let the NET_EVENT_IF_UP handler run so it can rejoin the mDNS
	 * multicast groups.
	 */
	k_sleep(K_MSEC(100));

	zassert_true(responder_answers_query(),
		     "Responder did not recover after the interface came back up");
}

/* Whether the interface is currently a member of the mDNS multicast groups.
 * A query is only delivered to the responder's socket while the group is
 * joined, so these mirror what the responder needs to keep working.
 */
static bool ipv4_group_joined(struct net_if *iface)
{
	const struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_if_mcast_addr *maddr;

	maddr = net_if_ipv4_maddr_lookup(&mcast, &iface);

	return maddr != NULL && net_if_ipv4_maddr_is_joined(maddr);
}

static bool ipv6_group_joined(struct net_if *iface)
{
	struct net_in6_addr mcast;
	struct net_if_mcast_addr *maddr;

	net_ipv6_addr_create(&mcast, 0xff02, 0, 0, 0, 0, 0, 0, 0x00fb);
	maddr = net_if_ipv6_maddr_lookup(&mcast, &iface);

	return maddr != NULL && net_if_ipv6_maddr_is_joined(maddr);
}

/* Same scenario as test_recovery_after_iface_down_up, but checking the IPv4
 * IGMP group. Bringing the interface fully down leaves the group; the
 * responder must rejoin it (224.0.0.251) when the interface comes back up.
 */
ZTEST(test_mdns_responder, test_ipv4_group_recovery_after_iface_down_up)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before the link went down");

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");

	k_sleep(K_MSEC(100));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after the interface came back up");
}

/* Recovery must put a fresh IGMP membership report on the wire, not just flip
 * the local is_joined flag. An IGMP-snooping switch that dropped its state
 * during the outage needs that report to resume forwarding the mDNS multicast.
 * This is the case that the connection-manager AUTO_IF_DOWN reporter hit:
 * net_if_down() followed by net_if_up().
 */
ZTEST(test_mdns_responder, test_ipv4_igmp_report_reemitted_on_iface_down_up)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before the link went down");

	zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
	k_sleep(K_MSEC(50));

	/* Count only what is emitted from here on (i.e. on the way back up). */
	igmp_report_count = 0;

	zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
	k_sleep(K_MSEC(200));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after the interface came back up");
	zassert_true(igmp_report_count > 0,
		     "No IGMP report was re-emitted for 224.0.0.251 on recovery");
}

/* Multicast addresses are reference counted. Recovery on NET_EVENT_IF_UP must
 * not take a new reference on every cycle, otherwise repeated link bounces
 * would leak references and the group could never actually be left. Cycle the
 * interface many times and verify the reference count stays bounded.
 */
static long ipv4_group_refcount(struct net_if *iface)
{
	const struct net_in_addr mcast = { { { 224, 0, 0, 251 } } };
	struct net_if_mcast_addr *maddr;

	maddr = net_if_ipv4_maddr_lookup(&mcast, &iface);
	if (maddr == NULL) {
		return -1;
	}

	return atomic_get(&maddr->atomic_ref);
}

ZTEST(test_mdns_responder, test_ipv4_group_ref_not_leaked_on_cycles)
{
	long ref_before, ref_after;

	ref_before = ipv4_group_refcount(iface1);
	zassert_true(ref_before > 0, "IPv4 mDNS group not joined at start");

	for (int i = 0; i < 5; i++) {
		zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
		zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
		k_sleep(K_MSEC(50));
	}

	for (int i = 0; i < 5; i++) {
		net_if_carrier_off(iface1);
		net_if_carrier_on(iface1);
		k_sleep(K_MSEC(50));
	}

	ref_after = ipv4_group_refcount(iface1);
	zassert_true(ref_after > 0, "IPv4 mDNS group not joined after cycling");
	zassert_equal(ref_after, ref_before,
		      "IPv4 mDNS group reference count leaked across cycles "
		      "(%ld -> %ld)", ref_before, ref_after);
}

static long ipv6_group_refcount(struct net_if *iface)
{
	struct net_in6_addr mcast;
	struct net_if_mcast_addr *maddr;

	net_ipv6_addr_create(&mcast, 0xff02, 0, 0, 0, 0, 0, 0, 0x00fb);

	maddr = net_if_ipv6_maddr_lookup(&mcast, &iface);
	if (maddr == NULL) {
		return -1;
	}

	return atomic_get(&maddr->atomic_ref);
}

ZTEST(test_mdns_responder, test_ipv6_group_ref_not_leaked_on_cycles)
{
	long ref_before, ref_after;

	ref_before = ipv6_group_refcount(iface1);
	zassert_true(ref_before > 0, "IPv6 mDNS group not joined at start");

	for (int i = 0; i < 5; i++) {
		zassert_ok(net_if_down(iface1), "Cannot bring the interface down");
		zassert_ok(net_if_up(iface1), "Cannot bring the interface back up");
		k_sleep(K_MSEC(50));
	}

	for (int i = 0; i < 5; i++) {
		net_if_carrier_off(iface1);
		net_if_carrier_on(iface1);
		k_sleep(K_MSEC(50));
	}

	ref_after = ipv6_group_refcount(iface1);
	zassert_true(ref_after > 0, "IPv6 mDNS group not joined after cycling");
	zassert_equal(ref_after, ref_before,
		      "IPv6 mDNS group reference count leaked across cycles "
		      "(%ld -> %ld)", ref_before, ref_after);
}

/* Same, but for a carrier loss (Ethernet cable unplugged/replugged) without an
 * administrative down.
 */
ZTEST(test_mdns_responder, test_ipv4_igmp_report_reemitted_on_carrier_off_on)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before carrier off");

	net_if_carrier_off(iface1);
	k_sleep(K_MSEC(50));

	igmp_report_count = 0;

	net_if_carrier_on(iface1);
	k_sleep(K_MSEC(200));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after carrier came back");
	zassert_true(igmp_report_count > 0,
		     "No IGMP report was re-emitted for 224.0.0.251 after carrier came back");
}

/* A carrier loss (Ethernet cable unplugged) without an administrative down
 * only marks the multicast groups as not joined; the responder must still be
 * a member of both the IPv4 and IPv6 mDNS groups once the carrier returns.
 */
ZTEST(test_mdns_responder, test_group_recovery_after_carrier_off_on)
{
	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not joined before carrier off");
	zassert_true(ipv6_group_joined(iface1),
		     "IPv6 mDNS group not joined before carrier off");

	net_if_carrier_off(iface1);
	net_if_carrier_on(iface1);

	k_sleep(K_MSEC(100));

	zassert_true(ipv4_group_joined(iface1),
		     "IPv4 mDNS group not rejoined after carrier came back");
	zassert_true(ipv6_group_joined(iface1),
		     "IPv6 mDNS group not rejoined after carrier came back");

	/* The responder must still answer queries after a carrier cycle. */
	zassert_true(responder_answers_query(),
		     "Responder did not recover after carrier came back");
}

/* The next two tests verify which interfaces the configured responder policy enables.
 * iface1 is dummy0 and iface2 is dummy1 (default names for the two dummy interfaces).
 * The policy test scenarios use allowlist "dummy0" and denylist "dummy1", so in both cases
 * iface1 runs mDNS while iface2 does not. Under the default ALL policy both
 * interfaces run mDNS.
 */

/* Recovery must also work on interfaces other than the first one. The old
 * NET_EVENT_IF_UP handler never rejoined the IPv6 MLD group (ff02::fb) for
 * any interface, so a second interface lost mDNS after a down/up cycle. (Its
 * IPv4 handling worked for in-bounds interface indices, so the IPv4 checks
 * here mainly guard against regressions in the reworked handler.) Verify both
 * groups are restored on the second interface after a down/up cycle.
 */
ZTEST(test_mdns_responder, test_second_iface_group_recovery_after_down_up)
{
	struct net_if *iface2 = net_if_get_by_index(2);

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zassert_not_null(iface2, "Second interface is NULL");

	zexpect_true(ipv4_group_joined(iface2),
		     "iface2 IPv4 mDNS group not joined before the link went down");
	zexpect_true(ipv6_group_joined(iface2),
		     "iface2 IPv6 mDNS group not joined before the link went down");

	zassert_ok(net_if_down(iface2), "Cannot bring the second interface down");
	zassert_ok(net_if_up(iface2), "Cannot bring the second interface back up");

	k_sleep(K_MSEC(100));

	zexpect_true(ipv4_group_joined(iface2),
		     "iface2 IPv4 mDNS group not rejoined after the interface came back up");
	zexpect_true(ipv6_group_joined(iface2),
		     "iface2 IPv6 mDNS group not rejoined after the interface came back up");
}

/* With a non-default interface policy in effect, the responder must operate on
 * the allowed interface (iface1) and stay off the excluded one (iface2). The
 * excluded interface must never join the mDNS multicast groups, not even after
 * a link recovery that would otherwise rejoin them.
 */
ZTEST(test_mdns_responder, test_iface_policy_excludes_iface2)
{
	struct net_if *iface2 = net_if_get_by_index(2);

	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zassert_not_null(iface2, "Second interface is NULL");

	/* The allowed interface still runs mDNS. */
	zexpect_true(ipv4_group_joined(iface1),
		     "policy-allowed iface1 not in the IPv4 mDNS group");
	zexpect_true(ipv6_group_joined(iface1),
		     "policy-allowed iface1 not in the IPv6 mDNS group");

	/* The excluded interface must not be a member of either group. */
	zexpect_false(ipv4_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv4 mDNS group");
	zexpect_false(ipv6_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv6 mDNS group");

	zassert_ok(net_if_down(iface2), "Cannot bring the second interface down");
	zassert_ok(net_if_up(iface2), "Cannot bring the second interface back up");

	k_sleep(K_MSEC(100));

	/* A recovery cycle must not sneak the excluded interface into the group. */
	zexpect_false(ipv4_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv4 mDNS group on recovery");
	zexpect_false(ipv6_group_joined(iface2),
		      "policy-excluded iface2 joined the IPv6 mDNS group on recovery");
}

/* The runtime control API must be able to take the responder off an interface
 * that it is currently running on, and put it back. Disabling drops the mDNS
 * multicast memberships (and closes the listener socket); enabling restores
 * them so that the responder answers queries again.
 */
ZTEST(test_mdns_responder, test_runtime_disable_then_enable_iface)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL);

	zexpect_true(ipv4_group_joined(iface1),
		     "iface1 not in the IPv4 mDNS group at start");
	zexpect_true(ipv6_group_joined(iface1),
		     "iface1 not in the IPv6 mDNS group at start");

	zexpect_ok(mdns_responder_disable_iface(iface1),
		   "Cannot disable the responder on iface1");
	k_sleep(K_MSEC(100));

	zexpect_false(ipv4_group_joined(iface1),
		      "iface1 still in the IPv4 mDNS group after disable");
	zexpect_false(ipv6_group_joined(iface1),
		      "iface1 still in the IPv6 mDNS group after disable");

	zexpect_ok(mdns_responder_enable_iface(iface1),
		   "Cannot re-enable the responder on iface1");
	k_sleep(K_MSEC(100));

	zexpect_true(ipv4_group_joined(iface1),
		     "iface1 not rejoined the IPv4 mDNS group after enable");
	zexpect_true(ipv6_group_joined(iface1),
		     "iface1 not rejoined the IPv6 mDNS group after enable");
	zexpect_true(responder_answers_query(),
		     "Responder did not answer after being re-enabled");
}

/* Argument validation for the runtime control API. */
ZTEST(test_mdns_responder, test_runtime_iface_control_bad_args)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL);

	zexpect_equal(mdns_responder_enable_iface(NULL), -EINVAL,
		      "enable_iface(NULL) should return -EINVAL");
	zexpect_equal(mdns_responder_disable_iface(NULL), -EINVAL,
		      "disable_iface(NULL) should return -EINVAL");
}

/* A runtime enable must override the build-time policy: an interface excluded
 * by the policy (iface2 == dummy1) can still be turned on at runtime, and
 * turned back off again.
 */
ZTEST(test_mdns_responder, test_runtime_enable_overrides_policy)
{
	struct net_if *iface2 = net_if_get_by_index(2);

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL);
	Z_TEST_SKIP_IFDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zexpect_not_null(iface2, "Second interface is NULL");

	/* Policy keeps iface2 off. */
	zexpect_false(ipv4_group_joined(iface2),
		      "policy-excluded iface2 is in the IPv4 mDNS group");
	zexpect_false(ipv6_group_joined(iface2),
		      "policy-excluded iface2 is in the IPv6 mDNS group");

	/* Runtime enable overrides the policy. */
	zexpect_ok(mdns_responder_enable_iface(iface2),
		   "Cannot enable the responder on iface2");
	k_sleep(K_MSEC(100));

	zexpect_true(ipv4_group_joined(iface2),
		     "iface2 not in the IPv4 mDNS group after runtime enable");
	zexpect_true(ipv6_group_joined(iface2),
		     "iface2 not in the IPv6 mDNS group after runtime enable");

	/* Turning it back off must drop the memberships again. Leave iface2 in
	 * the off state so the rest of the suite sees the policy default.
	 */
	zexpect_ok(mdns_responder_disable_iface(iface2),
		   "Cannot disable the responder on iface2");
	k_sleep(K_MSEC(100));

	zexpect_false(ipv4_group_joined(iface2),
		      "iface2 still in the IPv4 mDNS group after runtime disable");
	zexpect_false(ipv6_group_joined(iface2),
		      "iface2 still in the IPv6 mDNS group after runtime disable");
}

/* The test-only hooks are compiled together with runtime interface control
 * (they call mdns_close_listeners()), which is also the only configuration
 * where the teardown path this guards against is reachable. That availability
 * gate stays a compile-time #if; the policy applicability gate below is a
 * runtime skip.
 */
#if defined(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL)
extern int mdns_test_get_listener_sock(net_sa_family_t family, unsigned int slot);
extern int mdns_test_reinit_with_stale_slot(unsigned int slot);

/* A listener slot that the setup skips (here iface2 == dummy1 == slot 1, kept
 * off by the allowlist policy) must be marked closed (-1), not left at the
 * zero-initialized fd 0. Otherwise mdns_close_listeners() - run on every
 * runtime reconfigure - would treat the slot as open, unregister a zeroed
 * dispatcher and close(0), silently closing an unrelated descriptor.
 *
 * Reproduce the boot-time "never opened" condition by injecting fd 0 into the
 * excluded slot and re-running the setup, then assert the slot was closed.
 */
ZTEST(test_mdns_responder, test_excluded_listener_slot_marked_closed)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALLOWLIST);

	zexpect_ok(mdns_test_reinit_with_stale_slot(1),
		   "Cannot re-run mDNS listener setup");

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		zexpect_equal(mdns_test_get_listener_sock(NET_AF_INET, 1), -1,
			      "Excluded IPv4 listener slot left open (stale fd)");
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		zexpect_equal(mdns_test_get_listener_sock(NET_AF_INET6, 1), -1,
			      "Excluded IPv6 listener slot left open (stale fd)");
	}
}
#endif /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL */

/*
 * Parse the mDNS response and verify every AAAA answer belongs to expect
 * (the interface that received the query) and not to forbid.
 */
static void mh_check_aaaa_on_iface(struct net_pkt *pkt, struct net_if *expect,
				   struct net_if *forbid)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	struct net_in6_addr resp_addr;
	uint16_t ancount;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");
	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");

	ancount = net_ntohs(resp_header.ancount);
	zassert_true(ancount > 0, "Expected at least one answer");

	for (uint16_t i = 0; i < ancount; i++) {
		skip_labels(pkt);
		zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)),
			   "net_pkt read failed");
		zassert_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_AAAA,
			      "Expected AAAA answer only");
		zassert_equal(net_ntohs(resp_record.rdlength), sizeof(struct net_in6_addr),
			      "Invalid AAAA length");
		zassert_ok(net_pkt_read(pkt, &resp_addr, sizeof(resp_addr)),
			   "net_pkt read failed");
		zassert_not_null(net_if_ipv6_addr_lookup_by_iface(expect, &resp_addr),
				 "AAAA should belong to query iface");
		zassert_is_null(net_if_ipv6_addr_lookup_by_iface(forbid, &resp_addr),
				"AAAA must not come from other iface");
	}
}

/*
 * Inject a raw IPv6/UDP mDNS query on iface as if received from the network.
 * The packet is handed to net_recv_data() on that interface.
 */
static void mh_send_query(struct net_if *iface, const struct net_in6_addr *src,
			  const struct net_in6_addr *dst, const uint8_t *data, size_t len)
{
	struct net_pkt *pkt;
	uint8_t v6_buf[40];
	uint16_t payload_len = len + NET_UDPH_LEN;

	pkt = net_pkt_alloc_with_buffer(iface, NET_IPV6UDPH_LEN + len, NET_AF_UNSPEC, 0, K_FOREVER);
	zassert_not_null(pkt, "PKT is null");

	memset(v6_buf, 0, sizeof(v6_buf));
	v6_buf[0] = 0x60;
	memcpy(&v6_buf[8], src->s6_addr, 16);
	memcpy(&v6_buf[24], dst->s6_addr, 16);
	v6_buf[6] = NET_IPPROTO_UDP;
	v6_buf[7] = 255;

	zassert_ok(net_pkt_write(pkt, v6_buf, 4), "pkt write for v6 start failed");
	zassert_ok(net_pkt_write_be16(pkt, payload_len), "pkt write for v6 payload len failed");
	zassert_ok(net_pkt_write(pkt, &v6_buf[6], sizeof(v6_buf) - 6),
		   "pkt write for v6 rest failed");
	zassert_ok(net_pkt_write_be16(pkt, 5353), "pkt write for UDP src port failed");
	zassert_ok(net_pkt_write_be16(pkt, 5353), "pkt write for UDP dst port failed");
	zassert_ok(net_pkt_write_be16(pkt, payload_len), "pkt write for UDP length failed");
	zassert_ok(net_pkt_write_be16(pkt, 0), "pkt write for UDP checksum failed");
	zassert_ok(net_pkt_write(pkt, data, len), "net_pkt_write() for data failed");
	zassert_ok(net_recv_data(iface, pkt), "net_recv_data() failed");
}

/*
 * On a multi-homed host, mDNS AAAA answers must use an address from the
 * interface that received the query (socket BINDTODEVICE / recv iface),
 * not net_if_ipv6_select_src_iface() toward the querier.
 *
 * Layout:
 *   - iface1: default route, 2001:db8::/64
 *   - iface2: on-link /96, hosts the querier (fe80::99) and the GUA to advertise
 *
 * Query is injected on iface2; response AAAA must come from iface2, not iface1.
 */
ZTEST(test_mdns_responder, test_multihomed_aaaa_on_recv_iface)
{
	/* DNS query: zephyr.local, type AAAA, class IN */
	static const uint8_t hostname_query[] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c,
		0x00, 0x00, 0x1c, 0x00, 0x01
	};
	struct net_in6_addr mcast = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
					 0, 0, 0, 0, 0, 0, 0, 0xfb } } }; /* ff02::fb */
	struct net_if *iface2 = net_if_get_by_index(2);
	struct net_if_addr *ifaddr;
	int res;

	Z_TEST_SKIP_IFNDEF(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL);

	zassert_not_null(iface2, "iface2 missing");

	mh_response_pkt = NULL;
	mh_capture_active = true;
	test_started = true;

	/* iface1: upstream /64; made default so src selection would prefer it. */
	(void)net_if_ipv6_prefix_add(iface1, &mh_iface1_prefix, 64,
				     NET_IPV6_ND_INFINITE_LIFETIME);
	/* iface2: on-link /96 and the addresses the responder should advertise. */
	(void)net_if_ipv6_prefix_add(iface2, &mh_iface2_prefix, 96,
				     NET_IPV6_ND_INFINITE_LIFETIME);

	ifaddr = net_if_ipv6_addr_add(iface2, &mh_iface2_ll, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Failed to add iface2 LL");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	ifaddr = net_if_ipv6_addr_add(iface2, &mh_iface2_gua, NET_ADDR_MANUAL, 0);
	zassert_not_null(ifaddr, "Failed to add iface2 GUA");
	ifaddr->addr_state = NET_ADDR_PREFERRED;

	net_ipv6_nbr_add(iface2, &mh_querier_ll, net_if_get_link_addr(iface2), false,
			 NET_IPV6_NBR_STATE_STATIC);

	net_if_set_default(iface1);
	net_if_up(iface2);
	k_sleep(K_MSEC(500));

	/* Query arrives on iface2 from link-local querier fe80::99. */
	mh_send_query(iface2, &mh_querier_ll, &mcast, hostname_query, sizeof(hostname_query));

	res = k_sem_take(&mh_response_sem, RESPONSE_TIMEOUT);
	zassert_ok(res, "Did not receive mDNS response on iface2");

	mh_check_aaaa_on_iface(mh_response_pkt, iface2, iface1);

	mh_reset_capture();
}

static void add_extra_addr4(void)
{
	zassert_not_null(net_if_ipv4_addr_add(iface1, &extra_addr4, NET_ADDR_MANUAL, 0),
			 "Failed to add IPv4 addr");
}

static void send_name_query(const uint8_t *name, size_t name_len, uint16_t qtype)
{
	static uint8_t query[DNS_MSG_HEADER_SIZE + 128 + 4];
	size_t len = 0;

	zassert_true(name_len <= 128, "Name too long");

	memset(query, 0, DNS_MSG_HEADER_SIZE);
	query[5] = 1; /* QDCOUNT */
	len += DNS_MSG_HEADER_SIZE;

	memcpy(&query[len], name, name_len);
	len += name_len;

	sys_put_be16(qtype, &query[len]);
	len += sizeof(uint16_t);
	sys_put_be16(DNS_CLASS_IN, &query[len]);
	len += sizeof(uint16_t);

	send_msg(query, len);
}

ZTEST(test_mdns_responder, test_ipv4_ptr_query)
{
	add_extra_addr4();

	send_name_query(ipv4_rev_name, sizeof(ipv4_rev_name), DNS_RR_TYPE_PTR);

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");

	check_ptr_resp(response_pkts[0], ipv4_rev_name, sizeof(ipv4_rev_name));
}

ZTEST(test_mdns_responder, test_ipv4_ptr_query_other_addr)
{
	add_extra_addr4();

	send_name_query(ipv4_other_rev_name, sizeof(ipv4_other_rev_name), DNS_RR_TYPE_PTR);

	zexpect_not_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Spurious response");
}

ZTEST(test_mdns_responder, test_ipv4_a_query_reverse_name)
{
	add_extra_addr4();

	send_name_query(ipv4_rev_name, sizeof(ipv4_rev_name), DNS_RR_TYPE_A);

	zexpect_not_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Spurious response");
}

static const uint8_t zephyr_local_name[] = {
	6, 'z', 'e', 'p', 'h', 'y', 'r', 5, 'l', 'o', 'c', 'a', 'l', 0,
};

/* NSEC type bit maps: AAAA, and A with AAAA */
static const uint8_t nsec_aaaa[] = { 0x00, 0x00, 0x00, 0x08 };
static const uint8_t nsec_a_aaaa[] = { 0x40, 0x00, 0x00, 0x08 };

static void check_nsec_resp(struct net_pkt *pkt, const uint8_t *bitmap, size_t bitmap_len)
{
	struct dns_header resp_header;
	struct dns_rr resp_record;
	uint8_t name[sizeof(zephyr_local_name)];
	uint8_t rdata[DNS_POINTER_SIZE + 2 + sizeof(nsec_aaaa)];

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid answer count");

	zassert_ok(net_pkt_read(pkt, name, sizeof(name)), "net_pkt read failed");
	zexpect_mem_equal(name, zephyr_local_name, sizeof(name), "Wrong answer name");

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zexpect_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_NSEC, "Invalid record type");
	zexpect_equal(net_ntohs(resp_record.class_), DNS_CLASS_IN | DNS_CLASS_FLUSH,
		      "Invalid record class");
	zexpect_equal(net_ntohl(resp_record.ttl), CONFIG_MDNS_RESPONDER_TTL,
		      "Invalid TTL");
	zassert_equal(net_ntohs(resp_record.rdlength), DNS_POINTER_SIZE + 2 + bitmap_len,
		      "Invalid rdlength");

	zassert_ok(net_pkt_read(pkt, rdata, DNS_POINTER_SIZE + 2 + bitmap_len),
		   "net_pkt read failed");
	zexpect_equal(rdata[0], NS_CMPRSFLGS, "Invalid next domain name");
	zexpect_equal(rdata[1], DNS_MSG_HEADER_SIZE, "Invalid next domain name");
	zexpect_equal(rdata[2], 0, "Not window block 0");
	zexpect_equal(rdata[3], bitmap_len, "Invalid type bit map length");
	zexpect_mem_equal(&rdata[4], bitmap, bitmap_len, "Invalid type bit map");
}

ZTEST(test_mdns_responder, test_nsec_no_ipv4_address)
{
	/* The interface has IPv6 addresses only */
	send_name_query(zephyr_local_name, sizeof(zephyr_local_name), DNS_RR_TYPE_A);

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");
	check_nsec_resp(response_pkts[0], nsec_aaaa, sizeof(nsec_aaaa));
}

ZTEST(test_mdns_responder, test_nsec_txt_query)
{
	add_extra_addr4();

	send_name_query(zephyr_local_name, sizeof(zephyr_local_name), DNS_RR_TYPE_TXT);

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");
	check_nsec_resp(response_pkts[0], nsec_a_aaaa, sizeof(nsec_a_aaaa));
}

ZTEST(test_mdns_responder, test_nsec_legacy_unicast_query)
{
	static uint8_t query[] = {
		/* Header */
		0x43, 0x21, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		/* zephyr.local */
		0x06, 0x7a, 0x65, 0x70, 0x68, 0x79, 0x72, 0x05, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x00,
		/* A record */
		0x00, 0x01, 0x00, 0x01
	};
	uint8_t rdata[sizeof(zephyr_local_name) + 2 + sizeof(nsec_aaaa)];
	uint8_t qtail[DNS_QTYPE_LEN + DNS_QCLASS_LEN];
	struct dns_header resp_header;
	struct dns_rr resp_record;
	uint8_t name[sizeof(zephyr_local_name)];
	uint8_t ptr[DNS_POINTER_SIZE];
	struct net_pkt *pkt;

	send_msg_from_port(query, sizeof(query), 45678);

	zassert_ok(k_sem_take(&wait_data, RESPONSE_TIMEOUT), "Did not receive a response");

	pkt = response_pkts[0];
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	zassert_ok(net_pkt_skip(pkt, NET_IPV6UDPH_LEN), "net_pkt skip failed");

	zassert_ok(net_pkt_read(pkt, &resp_header, sizeof(resp_header)), "net_pkt read failed");
	zexpect_equal(net_ntohs(resp_header.id), 0x4321, "Invalid identifier");
	zassert_equal(net_ntohs(resp_header.qdcount), 1, "Invalid question count");
	zassert_equal(net_ntohs(resp_header.ancount), 1, "Invalid answer count");

	zassert_ok(net_pkt_read(pkt, name, sizeof(name)), "net_pkt read failed");
	zexpect_mem_equal(name, zephyr_local_name, sizeof(name), "Wrong question name");
	zassert_ok(net_pkt_read(pkt, qtail, sizeof(qtail)), "net_pkt read failed");
	zexpect_mem_equal(qtail, &query[sizeof(query) - sizeof(qtail)], sizeof(qtail),
			  "Wrong question type or class");

	zassert_ok(net_pkt_read(pkt, ptr, sizeof(ptr)), "net_pkt read failed");
	zexpect_equal(ptr[0], NS_CMPRSFLGS, "Invalid answer name");
	zexpect_equal(ptr[1], DNS_MSG_HEADER_SIZE, "Invalid answer name");

	zassert_ok(net_pkt_read(pkt, &resp_record, sizeof(resp_record)), "net_pkt read failed");
	zexpect_equal(net_ntohs(resp_record.type), DNS_RR_TYPE_NSEC, "Invalid record type");
	zexpect_equal(net_ntohs(resp_record.class_), DNS_CLASS_IN, "Invalid record class");
	zexpect_true(net_ntohl(resp_record.ttl) <= 10, "Invalid TTL %u",
		     net_ntohl(resp_record.ttl));
	zassert_equal(net_ntohs(resp_record.rdlength), sizeof(rdata), "Invalid rdlength");

	zassert_ok(net_pkt_read(pkt, rdata, sizeof(rdata)), "net_pkt read failed");
	zexpect_mem_equal(rdata, zephyr_local_name, sizeof(zephyr_local_name),
			  "Invalid next domain name");
	zexpect_equal(rdata[sizeof(zephyr_local_name)], 0, "Not window block 0");
	zexpect_equal(rdata[sizeof(zephyr_local_name) + 1], sizeof(nsec_aaaa),
		      "Invalid type bit map length");
	zexpect_mem_equal(&rdata[sizeof(zephyr_local_name) + 2], nsec_aaaa, sizeof(nsec_aaaa),
			  "Invalid type bit map");
}

static void test_ptrv4(const char *str, const struct net_in_addr *expected)
{
	struct net_in_addr actual;
	bool ret = mdns_responder_parse_ptrv4(str, &actual);

	zexpect_equal(ret, (expected != NULL));
	if (expected != NULL) {
		zexpect_mem_equal(&actual, expected, sizeof(struct net_in_addr));
	}
}

ZTEST(test_mdns_responder, test_ptrv4)
{
	test_ptrv4("0.0.0.0.in-addr.arpa", &(struct net_in_addr){.s4_addr = {}});
	test_ptrv4("4.3.2.1.in-addr.arpa", &(struct net_in_addr){.s4_addr = {1, 2, 3, 4}});
	test_ptrv4("004.3.2.1.in-addr.arpa", &(struct net_in_addr){.s4_addr = {1, 2, 3, 4}});
	test_ptrv4("103.102.101.100.in-addr.arpa",
		   &(struct net_in_addr){.s4_addr = {100, 101, 102, 103}});
	test_ptrv4("1.2.0.10.in-addr.arpa", &(struct net_in_addr){.s4_addr = {10, 0, 2, 1}});
	test_ptrv4("1.2.0.10.IN-addr.arpa", &(struct net_in_addr){.s4_addr = {10, 0, 2, 1}});
	test_ptrv4("1.2.0.10.IN-ADDR.ARPA", &(struct net_in_addr){.s4_addr = {10, 0, 2, 1}});

	/* four zeros */
	test_ptrv4("0000.0.0.0.in-addr.arpa", NULL);
	/* 256 is out of bounds */
	test_ptrv4("256.0.0.0.in-addr.arpa", NULL);
	/* . at the end */
	test_ptrv4("0.0.0.0.in-addr.arpa.", NULL);
	/* space at the end */
	test_ptrv4("0.0.0.0.in-addr.arpa ", NULL);
	/* one group too many */
	test_ptrv4("0.0.0.0.0.in-addr.arpa", NULL);
	/* one group is missing */
	test_ptrv4("0.0.0.in-addr.arpa", NULL);
	/* one group is empty */
	test_ptrv4("0..0.0.in-addr.arpa", NULL);
}

static void test_ptrv6(const char *str, const struct net_in6_addr *expected)
{
	struct net_in6_addr actual;
	bool ret = mdns_responder_parse_ptrv6(str, &actual);

	zexpect_equal(ret, (expected != NULL));
	if (expected != NULL) {
		zexpect_mem_equal(&actual, expected, sizeof(struct net_in6_addr));
	}
}

ZTEST(test_mdns_responder, test_ptrv6)
{
	test_ptrv6("1.a.f.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.8.b.d.0.1.0.0.2.ip6.arpa",
		   &(struct net_in6_addr){.s6_addr = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00,
						      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
						      0x0f, 0xa1}});

	test_ptrv6("1.a.f.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.8.b.d.0.1.0.0.2.IP6.ARPA",
		   &(struct net_in6_addr){.s6_addr = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00,
						      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
						      0x0f, 0xa1}});

	test_ptrv6("1.a.f.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.8.b.d.0.1.0.0.2.ip6.ARPA",
		   &(struct net_in6_addr){.s6_addr = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x00, 0x00,
						      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
						      0x0f, 0xa1}});

	/* g not a valid digit */
	test_ptrv6("g.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.ip6.arpa",
		   NULL);
	/* "00" is invalid */
	test_ptrv6("0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.00.ip6.arpa",
		   NULL);
	/* . at the end */
	test_ptrv6("0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.ip6.arpa.",
		   NULL);
	/* space at the end */
	test_ptrv6("0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.ip6.arpa ",
		   NULL);
	/* one group is missing */
	test_ptrv6("0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.ip6.arpa", NULL);
	/* one group too much */
	test_ptrv6("0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.ip6.arpa",
		   NULL);
}

ZTEST_SUITE(test_mdns_responder, NULL, test_setup, before, cleanup, NULL);
