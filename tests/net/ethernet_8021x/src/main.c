/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Runs the IEEE 802.1X supplicant on an Ethernet interface with a test driver. The test
 * plays the authenticator: it receives the frames the supplicant sends and injects the
 * EAPOL frames of an authenticator. A mock EAP method takes the place of a real one.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/eap_peer.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_8021x.h>
#include <zephyr/net/ethernet_mgmt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define EAPOL_VERSION 2U

#define EAPOL_TYPE_EAP_PACKET 0U
#define EAPOL_TYPE_START      1U
#define EAPOL_TYPE_LOGOFF     2U
#define EAPOL_TYPE_KEY        3U

#define EAPOL_HDR_LEN 4U

#define TYPE_MOCK NET_EAP_TYPE_EXPERIMENTAL

/* The first octet of a request tells the mock method how to behave. */
#define MOCK_CONTINUE 'c'
#define MOCK_SUCCEED  's'

#define TEST_IDENTITY "device@example.com"

/* Time for the supplicant thread to process a frame */
#define PROCESS_TIME K_MSEC(100)
#define TX_TIMEOUT   K_MSEC(500)

#define START_PERIOD K_SECONDS(CONFIG_NET_ETHERNET_8021X_START_PERIOD)
#define AUTH_PERIOD  K_SECONDS(CONFIG_NET_ETHERNET_8021X_AUTH_PERIOD)
#define HELD_PERIOD  K_SECONDS(CONFIG_NET_ETHERNET_8021X_HELD_PERIOD)

/* The next EAPOL-Start frame is due within this time */
#define START_TIMEOUT K_SECONDS(CONFIG_NET_ETHERNET_8021X_START_PERIOD + 1)

struct eth_fake_context {
	struct net_if *iface;
	struct net_eth_addr addr;
	struct k_sem tx_sem;
	/* The last EAPOL frame sent, starting at the EAPOL header */
	uint8_t eapol[NET_ETH_MTU];
	size_t eapol_len;
	struct net_eth_hdr eapol_hdr;
	/* Frames of other protocols sent */
	atomic_t other_frames;
	bool pae_filter;
};

static struct eth_fake_context eth_fake = {
	.addr = {{0x02, 0x00, 0x5e, 0x00, 0x53, 0x01}},
	.tx_sem = Z_SEM_INITIALIZER(eth_fake.tx_sem, 0, K_SEM_MAX_LIMIT),
};

/* A second interface, for the tests with more than one supplicant */
static struct eth_fake_context eth_fake2 = {
	.addr = {{0x02, 0x00, 0x5e, 0x00, 0x53, 0x03}},
	.tx_sem = Z_SEM_INITIALIZER(eth_fake2.tx_sem, 0, K_SEM_MAX_LIMIT),
};

static const struct net_eth_addr pae_group_addr = {{0x01, 0x80, 0xc2, 0x00, 0x00, 0x03}};

static const struct net_eth_addr authenticator_addr = {{0x02, 0x00, 0x5e, 0x00, 0x53, 0x02}};

static atomic_t authorized_events;
static atomic_t failed_events;

/* Status carried by the last event */
static struct net_eth_8021x_status event_status;

static void eth_fake_iface_init(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_fake_context *ctx = dev->data;

	ctx->iface = iface;

	net_if_set_link_addr(iface, ctx->addr.addr, sizeof(ctx->addr.addr), NET_LINK_ETHERNET);

	ethernet_init(iface);
}

static int eth_fake_send(const struct device *dev, struct net_pkt *pkt)
{
	struct eth_fake_context *ctx = dev->data;
	struct net_eth_hdr hdr;
	size_t len = net_pkt_get_len(pkt);

	net_pkt_cursor_init(pkt);

	if (len < sizeof(hdr) || net_pkt_read(pkt, &hdr, sizeof(hdr)) < 0) {
		return -EINVAL;
	}

	if (hdr.type != net_htons(NET_ETH_PTYPE_EAPOL)) {
		(void)atomic_inc(&ctx->other_frames);
		return 0;
	}

	len -= sizeof(hdr);
	if (len > sizeof(ctx->eapol) || net_pkt_read(pkt, ctx->eapol, len) < 0) {
		return -EINVAL;
	}

	ctx->eapol_hdr = hdr;
	ctx->eapol_len = len;
	k_sem_give(&ctx->tx_sem);

	return 0;
}

static enum ethernet_hw_caps eth_fake_get_capabilities(const struct device *dev,
						       struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_HW_FILTERING;
}

static int eth_fake_set_config(const struct device *dev, struct net_if *iface,
			       enum ethernet_config_type type, const struct ethernet_config *config)
{
	struct eth_fake_context *ctx = dev->data;

	ARG_UNUSED(iface);

	if (type != ETHERNET_CONFIG_TYPE_FILTER) {
		return -ENOTSUP;
	}

	if (memcmp(&config->filter.mac_address, &pae_group_addr, sizeof(pae_group_addr)) == 0) {
		ctx->pae_filter = config->filter.set;
	}

	return 0;
}

static DEVICE_API(ethernet, eth_fake_api) = {
	.iface_api.init = eth_fake_iface_init,
	.get_capabilities = eth_fake_get_capabilities,
	.set_config = eth_fake_set_config,
	.send = eth_fake_send,
};

ETH_NET_DEVICE_INIT(eth_fake, "eth_fake", NULL, NULL, &eth_fake, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api, NET_ETH_MTU);

ETH_NET_DEVICE_INIT(eth_fake2, "eth_fake2", NULL, NULL, &eth_fake2, NULL, CONFIG_ETH_INIT_PRIORITY,
		    &eth_fake_api, NET_ETH_MTU);

static int mock_init(struct net_eap_peer *peer, void **data)
{
	ARG_UNUSED(peer);
	ARG_UNUSED(data);

	return 0;
}

static void mock_process(struct net_eap_peer *peer, void *data, const uint8_t *req, size_t len,
			 uint8_t *resp, size_t resp_size, struct net_eap_peer_method_result *result)
{
	ARG_UNUSED(peer);
	ARG_UNUSED(data);

	if (len > 0U && req[0] == MOCK_SUCCEED) {
		result->state = NET_EAP_PEER_METHOD_DONE;
		result->decision = NET_EAP_PEER_DECISION_UNCOND_SUCC;
	} else {
		/* The authenticator may end the method with a failure */
		result->state = NET_EAP_PEER_METHOD_MAY_CONT;
	}

	zassert_true(len <= resp_size);
	memcpy(resp, req, len);
	result->resp_len = len;
}

NET_EAP_PEER_METHOD_DEFINE(mock, TYPE_MOCK, mock_init, NULL, mock_process);

static void event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
			  struct net_if *iface)
{
	if (iface != eth_fake.iface) {
		return;
	}

	zassert_equal(cb->info_length, sizeof(event_status));
	memcpy(&event_status, cb->info, sizeof(event_status));

	if (mgmt_event == NET_EVENT_ETHERNET_8021X_AUTHORIZED) {
		(void)atomic_inc(&authorized_events);
	} else {
		(void)atomic_inc(&failed_events);
	}
}

/* A protocol other than EAPOL, to see what the port lets through */
#define PTYPE_OTHER 0x88b5

static atomic_t other_received;

static enum net_verdict other_recv(struct net_if *iface, uint16_t ptype, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(ptype);

	(void)atomic_inc(&other_received);
	net_pkt_unref(pkt);

	return NET_OK;
}

ETH_NET_L3_REGISTER(OTHER, PTYPE_OTHER, other_recv);

static void other_inject(void)
{
	struct net_eth_hdr hdr = {
		.dst = eth_fake.addr,
		.src = authenticator_addr,
		.type = net_htons(PTYPE_OTHER),
	};
	struct net_pkt *pkt;

	pkt = net_pkt_rx_alloc_with_buffer(eth_fake.iface, sizeof(hdr), NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, &hdr, sizeof(hdr)));
	zassert_ok(net_recv_data(eth_fake.iface, pkt));

	k_sleep(PROCESS_TIME);
}

/* Receive an EAPOL frame from the authenticator. */
static void eapol_inject_on(struct eth_fake_context *ctx, const struct net_eth_addr *dst,
			    uint8_t type, uint16_t body_len, const uint8_t *body, size_t len)
{
	struct net_eth_hdr hdr = {
		.dst = *dst,
		.src = authenticator_addr,
		.type = net_htons(NET_ETH_PTYPE_EAPOL),
	};
	uint8_t eapol_hdr[EAPOL_HDR_LEN] = {EAPOL_VERSION, type};
	struct net_pkt *pkt;

	sys_put_be16(body_len, &eapol_hdr[2]);

	pkt = net_pkt_rx_alloc_with_buffer(ctx->iface, sizeof(hdr) + sizeof(eapol_hdr) + len,
					   NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt);

	zassert_ok(net_pkt_write(pkt, &hdr, sizeof(hdr)));
	zassert_ok(net_pkt_write(pkt, eapol_hdr, sizeof(eapol_hdr)));
	if (len > 0U) {
		zassert_ok(net_pkt_write(pkt, body, len));
	}

	zassert_ok(net_recv_data(ctx->iface, pkt));
}

static void eapol_inject(const struct net_eth_addr *dst, uint8_t type, uint16_t body_len,
			 const uint8_t *body, size_t len)
{
	eapol_inject_on(&eth_fake, dst, type, body_len, body, len);
}

static void eap_inject_on(struct eth_fake_context *ctx, uint8_t code, uint8_t id, uint8_t type,
			  const char *data)
{
	uint8_t eap[32];
	size_t len = NET_EAP_HDR_LEN;

	eap[0] = code;
	eap[1] = id;

	if (code == NET_EAP_CODE_REQUEST) {
		size_t data_len = strlen(data);

		zassert_true(NET_EAP_TYPE_HDR_LEN + data_len <= sizeof(eap));

		eap[4] = type;
		memcpy(&eap[NET_EAP_TYPE_HDR_LEN], data, data_len);
		len = NET_EAP_TYPE_HDR_LEN + data_len;
	}

	sys_put_be16(len, &eap[2]);

	eapol_inject_on(ctx, &pae_group_addr, EAPOL_TYPE_EAP_PACKET, len, eap, len);
}

static void eap_inject(uint8_t code, uint8_t id, uint8_t type, const char *data)
{
	eap_inject_on(&eth_fake, code, id, type, data);
}

/* Wait for the next EAPOL frame of the supplicant. */
static void expect_eapol_on(struct eth_fake_context *ctx, uint8_t type, k_timeout_t timeout)
{
	zassert_ok(k_sem_take(&ctx->tx_sem, timeout), "No EAPOL frame of type %u sent", type);

	zexpect_mem_equal(&ctx->eapol_hdr.dst, &pae_group_addr, sizeof(pae_group_addr),
			  "Frame not sent to the PAE group address");
	zexpect_mem_equal(&ctx->eapol_hdr.src, &ctx->addr, sizeof(ctx->addr));

	zassert_true(ctx->eapol_len >= EAPOL_HDR_LEN);
	zexpect_equal(ctx->eapol[0], EAPOL_VERSION);
	zassert_equal(ctx->eapol[1], type, "EAPOL frame of type %u sent", ctx->eapol[1]);
	zassert_equal(sys_get_be16(&ctx->eapol[2]), ctx->eapol_len - EAPOL_HDR_LEN);
}

static void expect_eapol(uint8_t type, k_timeout_t timeout)
{
	expect_eapol_on(&eth_fake, type, timeout);
}

static void expect_eap_response_on(struct eth_fake_context *ctx, uint8_t id, uint8_t type,
				   const char *data)
{
	const uint8_t *eap = &ctx->eapol[EAPOL_HDR_LEN];
	size_t len = strlen(data);

	expect_eapol_on(ctx, EAPOL_TYPE_EAP_PACKET, TX_TIMEOUT);

	zassert_equal(ctx->eapol_len, EAPOL_HDR_LEN + NET_EAP_TYPE_HDR_LEN + len);
	zexpect_equal(eap[0], NET_EAP_CODE_RESPONSE);
	zexpect_equal(eap[1], id);
	zexpect_equal(eap[4], type);
	zexpect_mem_equal(&eap[NET_EAP_TYPE_HDR_LEN], data, len);
}

static void expect_eap_response(uint8_t id, uint8_t type, const char *data)
{
	expect_eap_response_on(&eth_fake, id, type, data);
}

static void expect_no_eapol(k_timeout_t timeout)
{
	zexpect_equal(k_sem_take(&eth_fake.tx_sem, timeout), -EAGAIN, "EAPOL frame of type %u sent",
		      eth_fake.eapol[1]);
}

static void expect_state(enum net_eth_8021x_state state, bool authorized, bool authenticated)
{
	struct net_eth_8021x_status status;

	zassert_ok(net_eth_8021x_status_get(eth_fake.iface, &status));
	zexpect_equal(status.state, state, "Unexpected state %d", status.state);
	zexpect_equal(status.authorized, authorized);
	zexpect_equal(status.authenticated, authenticated);
	zexpect_equal(net_if_is_dormant(eth_fake.iface), !authorized);
}

static void expect_event_status(enum net_eth_8021x_state state, bool authorized, bool authenticated)
{
	zexpect_equal(event_status.state, state, "Unexpected state %d", event_status.state);
	zexpect_equal(event_status.authorized, authorized);
	zexpect_equal(event_status.authenticated, authenticated);
}

/* Run an authentication from the Identity request to the outcome. */
static void authenticate(uint8_t id, bool success)
{
	eap_inject(NET_EAP_CODE_REQUEST, id, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(id, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);

	eap_inject(NET_EAP_CODE_REQUEST, id + 1U, TYPE_MOCK, "c");
	expect_eap_response(id + 1U, TYPE_MOCK, "c");

	eap_inject(NET_EAP_CODE_REQUEST, id + 2U, TYPE_MOCK, success ? "s" : "c");
	expect_eap_response(id + 2U, TYPE_MOCK, success ? "s" : "c");

	eap_inject(success ? NET_EAP_CODE_SUCCESS : NET_EAP_CODE_FAILURE, id + 2U, 0U, NULL);
	k_sleep(PROCESS_TIME);
}

static const struct net_eth_8021x_config config = {
	.eap.identity = TEST_IDENTITY,
};

static const struct net_eth_8021x_config config_allow_unauthenticated = {
	.eap.identity = TEST_IDENTITY,
	.allow_unauthenticated = true,
};

static void *ethernet_8021x_setup(void)
{
	static struct net_mgmt_event_callback cb;

	net_mgmt_init_event_callback(&cb, event_handler,
				     NET_EVENT_ETHERNET_8021X_AUTHORIZED |
					     NET_EVENT_ETHERNET_8021X_FAILED);
	net_mgmt_add_event_callback(&cb);

	return NULL;
}

static void ethernet_8021x_before(void *fixture)
{
	ARG_UNUSED(fixture);

	net_eth_carrier_on(eth_fake.iface);
	k_sleep(PROCESS_TIME);

	k_sem_reset(&eth_fake.tx_sem);
	atomic_clear(&authorized_events);
	atomic_clear(&failed_events);
	atomic_clear(&other_received);
}

static void ethernet_8021x_after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)net_eth_8021x_disable(eth_fake.iface);
	k_sleep(PROCESS_TIME);
}

ZTEST_SUITE(ethernet_8021x, NULL, ethernet_8021x_setup, ethernet_8021x_before, ethernet_8021x_after,
	    NULL);

ZTEST(ethernet_8021x, test_arguments)
{
	struct net_eth_8021x_status status;

	zexpect_equal(net_eth_8021x_enable(NULL, &config), -EINVAL);
	zexpect_equal(net_eth_8021x_enable(eth_fake.iface, NULL), -EINVAL);
	zexpect_equal(net_eth_8021x_disable(eth_fake.iface), -ENOENT);
	zexpect_equal(net_eth_8021x_status_get(eth_fake.iface, &status), -ENOENT);
	zexpect_equal(net_eth_8021x_status_get(eth_fake.iface, NULL), -EINVAL);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	zexpect_equal(net_eth_8021x_enable(eth_fake.iface, &config), -EALREADY);
	zexpect_ok(net_eth_8021x_disable(eth_fake.iface));
}

ZTEST(ethernet_8021x, test_start)
{
	zexpect_false(eth_fake.pae_filter);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));

	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
	zexpect_equal(eth_fake.eapol_len, EAPOL_HDR_LEN);
	zexpect_true(eth_fake.pae_filter, "PAE group address not in the receive filter");
	expect_state(NET_ETH_8021X_CONNECTING, false, false);
	zexpect_equal(net_if_oper_state(eth_fake.iface), NET_IF_OPER_DORMANT);

	/* The frame is repeated until an authenticator reacts */
	expect_no_eapol(K_SECONDS(CONFIG_NET_ETHERNET_8021X_START_PERIOD - 1));
	expect_eapol(EAPOL_TYPE_START, K_SECONDS(2));
}

ZTEST(ethernet_8021x, test_authentication)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* Nothing but EAPOL leaves the interface before the port is authorized */
	k_sleep(K_SECONDS(1));
	atomic_clear(&eth_fake.other_frames);

	eap_inject(NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
	expect_state(NET_ETH_8021X_AUTHENTICATING, false, false);

	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "s");
	expect_eap_response(2U, TYPE_MOCK, "s");

	zexpect_equal(atomic_get(&eth_fake.other_frames), 0);
	zexpect_equal(atomic_get(&authorized_events), 0);

	eap_inject(NET_EAP_CODE_SUCCESS, 2U, 0U, NULL);
	k_sleep(K_SECONDS(1));

	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
	zexpect_equal(net_if_oper_state(eth_fake.iface), NET_IF_OPER_UP);
	zexpect_equal(atomic_get(&authorized_events), 1);
	zexpect_equal(atomic_get(&failed_events), 0);
	expect_event_status(NET_ETH_8021X_AUTHENTICATED, true, true);
	zexpect_true(atomic_get(&eth_fake.other_frames) > 0,
		     "The IP stack did not start on the authorized port");

	/* The supplicant has nothing to send while it is authenticated */
	expect_no_eapol(K_SECONDS(2 * CONFIG_NET_ETHERNET_8021X_AUTH_PERIOD));

	/* Nor when it is disabled, which leaves the port to the interface */
	zassert_ok(net_eth_8021x_disable(eth_fake.iface));
	expect_no_eapol(TX_TIMEOUT);
	zexpect_false(eth_fake.pae_filter);
	zexpect_false(net_if_is_dormant(eth_fake.iface));
}

ZTEST(ethernet_8021x, test_unicast_request)
{
	const uint8_t identity[] = {NET_EAP_CODE_REQUEST, 5U, 0U, 5U, NET_EAP_TYPE_IDENTITY};

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* An authenticator that knows the supplicant may address it directly */
	eapol_inject(&eth_fake.addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity), identity,
		     sizeof(identity));
	expect_eap_response(5U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
}

ZTEST(ethernet_8021x, test_rejected)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	eap_inject(NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
	eap_inject(NET_EAP_CODE_FAILURE, 1U, 0U, NULL);
	k_sleep(PROCESS_TIME);

	expect_state(NET_ETH_8021X_HELD, false, false);
	zexpect_equal(atomic_get(&failed_events), 1);
	zexpect_equal(atomic_get(&authorized_events), 0);
	expect_event_status(NET_ETH_8021X_HELD, false, false);

	/* The supplicant tries again after a while */
	expect_no_eapol(K_SECONDS(CONFIG_NET_ETHERNET_8021X_HELD_PERIOD - 1));
	expect_eapol(EAPOL_TYPE_START, K_SECONDS(2));
	expect_state(NET_ETH_8021X_CONNECTING, false, false);

	authenticate(10U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
}

ZTEST(ethernet_8021x, test_no_authenticator)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));

	for (int i = 0; i < CONFIG_NET_ETHERNET_8021X_MAX_START; i++) {
		expect_state(NET_ETH_8021X_CONNECTING, false, false);
		expect_eapol(EAPOL_TYPE_START, START_TIMEOUT);
	}

	k_sleep(START_PERIOD);
	k_sleep(PROCESS_TIME);

	expect_state(NET_ETH_8021X_HELD, false, false);
	zexpect_equal(atomic_get(&failed_events), 1);

	/* And again after a while */
	expect_eapol(EAPOL_TYPE_START, K_SECONDS(CONFIG_NET_ETHERNET_8021X_HELD_PERIOD + 1));
}

ZTEST(ethernet_8021x, test_no_authenticator_allowed)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config_allow_unauthenticated));

	for (int i = 0; i < CONFIG_NET_ETHERNET_8021X_MAX_START; i++) {
		expect_eapol(EAPOL_TYPE_START, START_TIMEOUT);
	}

	k_sleep(START_PERIOD);
	k_sleep(PROCESS_TIME);

	expect_state(NET_ETH_8021X_AUTHENTICATED, true, false);
	zexpect_equal(atomic_get(&authorized_events), 1);
	zexpect_equal(atomic_get(&failed_events), 0);
	expect_event_status(NET_ETH_8021X_AUTHENTICATED, true, false);
	expect_no_eapol(HELD_PERIOD);

	/* An authenticator that shows up later is answered. The port is open already, the
	 * event tells that it is authenticated now.
	 */
	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
	zexpect_equal(atomic_get(&authorized_events), 2);
	expect_event_status(NET_ETH_8021X_AUTHENTICATED, true, true);
}

ZTEST(ethernet_8021x, test_success_without_request)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* A supplicant that has to authenticate does not take the word of the authenticator */
	eap_inject(NET_EAP_CODE_SUCCESS, 0U, 0U, NULL);
	k_sleep(PROCESS_TIME);
	expect_state(NET_ETH_8021X_CONNECTING, false, false);
	zexpect_equal(atomic_get(&authorized_events), 0);

	zassert_ok(net_eth_8021x_disable(eth_fake.iface));
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config_allow_unauthenticated));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	eap_inject(NET_EAP_CODE_SUCCESS, 0U, 0U, NULL);
	k_sleep(PROCESS_TIME);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, false);
	zexpect_equal(atomic_get(&authorized_events), 1);
	expect_event_status(NET_ETH_8021X_AUTHENTICATED, true, false);
	expect_no_eapol(START_PERIOD);
}

ZTEST(ethernet_8021x, test_authenticator_without_authentication)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config_allow_unauthenticated));
	expect_eapol(EAPOL_TYPE_START, START_TIMEOUT);

	/* An authenticator that only refuses is not the same as none */
	eap_inject(NET_EAP_CODE_FAILURE, 0U, 0U, NULL);

	for (int i = 1; i < CONFIG_NET_ETHERNET_8021X_MAX_START; i++) {
		expect_eapol(EAPOL_TYPE_START, START_TIMEOUT);
	}

	k_sleep(START_PERIOD);
	k_sleep(PROCESS_TIME);

	expect_state(NET_ETH_8021X_HELD, false, false);
	zexpect_equal(atomic_get(&authorized_events), 0);
	zexpect_equal(atomic_get(&failed_events), 1);
}

ZTEST(ethernet_8021x, test_receive)
{
	other_inject();
	zexpect_equal(atomic_get(&other_received), 1);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* Nothing but EAPOL is received on a port that is not authorized */
	other_inject();
	zexpect_equal(atomic_get(&other_received), 1);

	authenticate(1U, true);
	other_inject();
	zexpect_equal(atomic_get(&other_received), 2);
}

/* Frames the supplicant itself did not send, as a bridge or a queue of the interface
 * would hand them to the Ethernet L2.
 */
static void other_send(void)
{
	struct net_pkt *pkt;

	pkt = net_pkt_alloc_with_buffer(eth_fake.iface, 4U, NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write_be32(pkt, 0U));
	net_pkt_set_ll_proto_type(pkt, PTYPE_OTHER);
	(void)net_linkaddr_copy(net_pkt_lladdr_src(pkt), net_if_get_link_addr(eth_fake.iface));
	(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt), authenticator_addr.addr,
			       sizeof(authenticator_addr.addr));

	if (net_if_try_send_data(eth_fake.iface, pkt, K_NO_WAIT) == NET_DROP) {
		net_pkt_unref(pkt);
	}

	k_sleep(PROCESS_TIME);
}

ZTEST(ethernet_8021x, test_send)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* Whoever hands it to the interface, nothing but EAPOL leaves a port that is not
	 * authorized.
	 */
	k_sleep(K_SECONDS(1));
	atomic_clear(&eth_fake.other_frames);
	other_send();
	zexpect_equal(atomic_get(&eth_fake.other_frames), 0);

	authenticate(1U, true);
	atomic_clear(&eth_fake.other_frames);
	other_send();
	zexpect_true(atomic_get(&eth_fake.other_frames) > 0);

	/* And nothing again once the authenticator closed the port */
	authenticate(10U, false);
	expect_state(NET_ETH_8021X_HELD, false, false);
	atomic_clear(&eth_fake.other_frames);
	other_send();
	zexpect_equal(atomic_get(&eth_fake.other_frames), 0);
}

ZTEST(ethernet_8021x, test_receive_packet_socket)
{
	const uint8_t identity[] = {NET_EAP_CODE_REQUEST, 1U, 0U, 5U, NET_EAP_TYPE_IDENTITY};
	/* An EAPOL-Start frame with a priority tag */
	const uint8_t tagged[] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x03, 0x02, 0x00, 0x5e, 0x00,
				  0x53, 0x02, 0x81, 0x00, 0xe0, 0x00, 0x88, 0x8e, EAPOL_VERSION,
				  EAPOL_TYPE_START, 0x00, 0x00};
	struct net_sockaddr_ll addr = {
		.sll_family = NET_AF_PACKET,
		.sll_ifindex = net_if_get_by_iface(eth_fake.iface),
		.sll_protocol = net_htons(NET_ETH_PTYPE_ALL),
	};
	struct net_pkt *pkt;
	uint8_t buf[64];
	int sock;

	sock = zsock_socket(NET_AF_PACKET, NET_SOCK_RAW, net_htons(NET_ETH_PTYPE_ALL));
	zassert_true(sock >= 0, "socket failed (%d)", errno);
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)));

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* A packet socket is a receiver like any other on a port that is not authorized */
	other_inject();
	zexpect_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT), -1);

	/* EAPOL frames are let through, with a priority tag too */
	pkt = net_pkt_rx_alloc_with_buffer(eth_fake.iface, sizeof(tagged), NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, tagged, sizeof(tagged)));
	zassert_ok(net_recv_data(eth_fake.iface, pkt));
	k_sleep(PROCESS_TIME);
	zexpect_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT), sizeof(tagged));

	eapol_inject(&pae_group_addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity), identity,
		     sizeof(identity));
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
	zexpect_true(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT) > 0);

	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "s");
	expect_eap_response(2U, TYPE_MOCK, "s");
	eap_inject(NET_EAP_CODE_SUCCESS, 2U, 0U, NULL);
	k_sleep(PROCESS_TIME);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);

	/* Drain the EAPOL frames, then see the other protocol arrive */
	while (zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT) > 0) {
	}

	other_inject();
	zexpect_true(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT) > 0);

	zassert_ok(zsock_close(sock));
}

ZTEST(ethernet_8021x, test_receive_without_supplicant)
{
	const uint8_t identity[] = {NET_EAP_CODE_REQUEST, 1U, 0U, 5U, NET_EAP_TYPE_IDENTITY};
	struct net_sockaddr_ll addr = {
		.sll_family = NET_AF_PACKET,
		.sll_ifindex = net_if_get_by_iface(eth_fake.iface),
		.sll_protocol = net_htons(NET_ETH_PTYPE_EAPOL),
	};
	uint8_t buf[32];
	int sock;

	sock = zsock_socket(NET_AF_PACKET, NET_SOCK_DGRAM, net_htons(NET_ETH_PTYPE_EAPOL));
	zassert_true(sock >= 0, "socket failed (%d)", errno);
	zassert_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)));

	/* The EAPOL frames of an interface without a supplicant are left to others */
	eapol_inject(&pae_group_addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity), identity,
		     sizeof(identity));
	k_sleep(PROCESS_TIME);
	zexpect_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT),
		      EAPOL_HDR_LEN + sizeof(identity));

	/* The supplicant keeps the frames of its interface */
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	eapol_inject(&pae_group_addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity), identity,
		     sizeof(identity));
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
	zexpect_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT), -1);

	zassert_ok(zsock_close(sock));
}

ZTEST(ethernet_8021x, test_logoff)
{
	zexpect_equal(net_eth_8021x_logoff(eth_fake.iface), -ENOENT);
	zexpect_equal(net_eth_8021x_logon(eth_fake.iface), -ENOENT);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
	zexpect_equal(net_eth_8021x_logon(eth_fake.iface), -EALREADY);

	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);

	/* The authenticator is told, and the port is closed on this side too */
	zassert_ok(net_eth_8021x_logoff(eth_fake.iface));
	expect_eapol(EAPOL_TYPE_LOGOFF, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_LOGOFF, false, false);
	zexpect_equal(net_if_oper_state(eth_fake.iface), NET_IF_OPER_DORMANT);
	zexpect_equal(net_eth_8021x_logoff(eth_fake.iface), -EALREADY);

	/* An authenticator gets no answer from a supplicant that is logged off */
	eap_inject(NET_EAP_CODE_REQUEST, 5U, NET_EAP_TYPE_IDENTITY, "");
	expect_no_eapol(START_PERIOD);
	expect_state(NET_ETH_8021X_LOGOFF, false, false);

	/* Which it still is, and says again, on the port the cable is plugged into next */
	net_eth_carrier_off(eth_fake.iface);
	k_sleep(PROCESS_TIME);
	expect_state(NET_ETH_8021X_DISCONNECTED, false, false);
	net_eth_carrier_on(eth_fake.iface);
	expect_eapol(EAPOL_TYPE_LOGOFF, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_LOGOFF, false, false);
	expect_no_eapol(START_PERIOD);

	zassert_ok(net_eth_8021x_logon(eth_fake.iface));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_CONNECTING, false, false);

	authenticate(10U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
	zexpect_equal(atomic_get(&authorized_events), 2);
}

ZTEST(ethernet_8021x, test_logoff_during_authentication)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	eap_inject(NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);

	zassert_ok(net_eth_8021x_logoff(eth_fake.iface));
	expect_eapol(EAPOL_TYPE_LOGOFF, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_LOGOFF, false, false);

	/* The authenticator may not have seen the frame, its next request is not answered */
	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "s");
	expect_no_eapol(TX_TIMEOUT);
}

ZTEST(ethernet_8021x, test_logoff_without_carrier)
{
	net_eth_carrier_off(eth_fake.iface);
	k_sleep(PROCESS_TIME);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	zassert_ok(net_eth_8021x_logoff(eth_fake.iface));
	expect_state(NET_ETH_8021X_DISCONNECTED, false, false);
	expect_no_eapol(TX_TIMEOUT);

	/* The frame is sent once there is a link to send it on */
	net_eth_carrier_on(eth_fake.iface);
	expect_eapol(EAPOL_TYPE_LOGOFF, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_LOGOFF, false, false);
	expect_no_eapol(START_PERIOD);
}

ZTEST(ethernet_8021x, test_reauthentication)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);

	/* The port stays open while the authenticator authenticates the supplicant again */
	eap_inject(NET_EAP_CODE_REQUEST, 20U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(20U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
	expect_state(NET_ETH_8021X_AUTHENTICATING, true, true);

	eap_inject(NET_EAP_CODE_REQUEST, 21U, TYPE_MOCK, "s");
	expect_eap_response(21U, TYPE_MOCK, "s");
	eap_inject(NET_EAP_CODE_SUCCESS, 21U, 0U, NULL);
	k_sleep(PROCESS_TIME);

	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
	zexpect_equal(atomic_get(&authorized_events), 1, "Port authorized more than once");

	/* A failed one closes it */
	authenticate(30U, false);
	expect_state(NET_ETH_8021X_HELD, false, false);
	zexpect_equal(atomic_get(&failed_events), 1);
}

ZTEST(ethernet_8021x, test_authenticator_timeout)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	eap_inject(NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);

	/* The repeated request gets the same response */
	eap_inject(NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);

	/* Without a next request the supplicant starts over */
	expect_no_eapol(K_SECONDS(CONFIG_NET_ETHERNET_8021X_AUTH_PERIOD - 1));
	expect_eapol(EAPOL_TYPE_START, K_SECONDS(2));
	expect_state(NET_ETH_8021X_CONNECTING, false, false);
}

ZTEST(ethernet_8021x, test_carrier)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);

	net_eth_carrier_off(eth_fake.iface);
	k_sleep(PROCESS_TIME);
	expect_state(NET_ETH_8021X_DISCONNECTED, false, false);
	expect_no_eapol(START_PERIOD);

	/* The port the cable is plugged into again has to be authorized anew */
	net_eth_carrier_on(eth_fake.iface);
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_CONNECTING, false, false);
	zexpect_equal(net_if_oper_state(eth_fake.iface), NET_IF_OPER_DORMANT);

	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
	zexpect_equal(atomic_get(&authorized_events), 2);
}

ZTEST(ethernet_8021x, test_carrier_bounce)
{
	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);

	/* The carrier is back before any thread gets to follow its loss: the Ethernet L2
	 * sees no change, and the new link is authorized anew nonetheless.
	 */
	k_sched_lock();
	net_eth_carrier_off(eth_fake.iface);
	net_eth_carrier_on(eth_fake.iface);
	k_sched_unlock();

	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
	expect_state(NET_ETH_8021X_CONNECTING, false, false);
	zexpect_equal(net_if_oper_state(eth_fake.iface), NET_IF_OPER_DORMANT);
}

ZTEST(ethernet_8021x, test_enable_without_carrier)
{
	net_eth_carrier_off(eth_fake.iface);
	k_sleep(PROCESS_TIME);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_no_eapol(START_PERIOD);
	expect_state(NET_ETH_8021X_DISCONNECTED, false, false);

	/* The link partner gets some time before the first frame is sent */
	net_eth_carrier_on(eth_fake.iface);
	expect_no_eapol(K_MSEC(CONFIG_NET_ETHERNET_8021X_START_DELAY / 2));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
}

ZTEST(ethernet_8021x, test_request_before_start)
{
	net_eth_carrier_off(eth_fake.iface);
	k_sleep(PROCESS_TIME);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));

	/* An authenticator that is faster than the first EAPOL-Start is answered at once */
	net_eth_carrier_on(eth_fake.iface);
	k_sleep(K_MSEC(CONFIG_NET_ETHERNET_8021X_START_DELAY / 2));
	expect_state(NET_ETH_8021X_CONNECTING, false, false);

	authenticate(1U, true);
	expect_state(NET_ETH_8021X_AUTHENTICATED, true, true);
	expect_no_eapol(START_PERIOD);
}

ZTEST(ethernet_8021x, test_ignored_frames)
{
	const uint8_t identity[] = {NET_EAP_CODE_REQUEST, 1U, 0U, 5U, NET_EAP_TYPE_IDENTITY};
	const uint8_t padded[] = {NET_EAP_CODE_REQUEST,  1U, 0U, 5U,
				  NET_EAP_TYPE_IDENTITY, 0U, 0U, 0U};

	/* No supplicant on the interface */
	eapol_inject(&pae_group_addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity), identity,
		     sizeof(identity));
	expect_no_eapol(TX_TIMEOUT);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);

	/* Frames a supplicant has no use for */
	eapol_inject(&pae_group_addr, EAPOL_TYPE_START, 0U, NULL, 0U);
	eapol_inject(&pae_group_addr, EAPOL_TYPE_LOGOFF, 0U, NULL, 0U);
	eapol_inject(&pae_group_addr, EAPOL_TYPE_KEY, sizeof(identity), identity, sizeof(identity));
	expect_no_eapol(TX_TIMEOUT);

	/* Packet body length beyond the frame */
	eapol_inject(&pae_group_addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity) + 1U, identity,
		     sizeof(identity));
	expect_no_eapol(TX_TIMEOUT);
	expect_state(NET_ETH_8021X_CONNECTING, false, false);

	/* Octets after the packet body are padding */
	eapol_inject(&pae_group_addr, EAPOL_TYPE_EAP_PACKET, sizeof(identity), padded,
		     sizeof(padded));
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
}

ZTEST(ethernet_8021x, test_two_supplicants)
{
	struct net_eth_8021x_status status;

	net_eth_carrier_on(eth_fake2.iface);
	k_sleep(PROCESS_TIME);
	k_sem_reset(&eth_fake2.tx_sem);

	zassert_ok(net_eth_8021x_enable(eth_fake.iface, &config));
	expect_eapol(EAPOL_TYPE_START, TX_TIMEOUT);
	zassert_ok(net_eth_8021x_enable(eth_fake2.iface, &config));
	expect_eapol_on(&eth_fake2, EAPOL_TYPE_START, TX_TIMEOUT);

	/* Two authentications that take turns */
	eap_inject(NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response(1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);
	eap_inject_on(&eth_fake2, NET_EAP_CODE_REQUEST, 1U, NET_EAP_TYPE_IDENTITY, "");
	expect_eap_response_on(&eth_fake2, 1U, NET_EAP_TYPE_IDENTITY, TEST_IDENTITY);

	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "first");
	expect_eap_response(2U, TYPE_MOCK, "first");
	eap_inject_on(&eth_fake2, NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "second");
	expect_eap_response_on(&eth_fake2, 2U, TYPE_MOCK, "second");

	/* Each supplicant repeats its own response, whoever was served last */
	memset(eth_fake.eapol, 0, sizeof(eth_fake.eapol));
	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "first");
	expect_eap_response(2U, TYPE_MOCK, "first");

	memset(eth_fake2.eapol, 0, sizeof(eth_fake2.eapol));
	eap_inject_on(&eth_fake2, NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "second");
	expect_eap_response_on(&eth_fake2, 2U, TYPE_MOCK, "second");

	memset(eth_fake.eapol, 0, sizeof(eth_fake.eapol));
	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "first");
	expect_eap_response(2U, TYPE_MOCK, "first");

	/* The outcome of one does not affect the other */
	eap_inject_on(&eth_fake2, NET_EAP_CODE_REQUEST, 3U, TYPE_MOCK, "s");
	expect_eap_response_on(&eth_fake2, 3U, TYPE_MOCK, "s");
	eap_inject_on(&eth_fake2, NET_EAP_CODE_SUCCESS, 3U, 0U, NULL);
	k_sleep(PROCESS_TIME);

	zassert_ok(net_eth_8021x_status_get(eth_fake2.iface, &status));
	zexpect_equal(status.state, NET_ETH_8021X_AUTHENTICATED);
	zexpect_false(net_if_is_dormant(eth_fake2.iface));
	expect_state(NET_ETH_8021X_AUTHENTICATING, false, false);

	eap_inject(NET_EAP_CODE_REQUEST, 2U, TYPE_MOCK, "first");
	expect_eap_response(2U, TYPE_MOCK, "first");

	zassert_ok(net_eth_8021x_logoff(eth_fake2.iface));
	expect_eapol_on(&eth_fake2, EAPOL_TYPE_LOGOFF, TX_TIMEOUT);
	zassert_ok(net_eth_8021x_disable(eth_fake2.iface));
	zexpect_equal(net_eth_8021x_status_get(eth_fake2.iface, &status), -ENOENT);
	expect_state(NET_ETH_8021X_AUTHENTICATING, false, false);
}
