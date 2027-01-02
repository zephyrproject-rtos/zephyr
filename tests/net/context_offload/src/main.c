/*
 * Copyright (c) 2026 Arduino SA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * TCP contexts used on a net-offloaded interface while the default interface
 * is native: net_context_get() allocates a native TCP connection for them,
 * and net_context_put() must release it, also when the driver releases the
 * context in its put.
 */

#include <zephyr/ztest.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/offloaded_netdev.h>
#include <zephyr/net/dummy.h>

/* TCP connections are released from the TCP work queue */
#define RELEASE_WAIT K_MSEC(50)

static atomic_t offload_puts;

/* Some drivers drop the application and stack references themselves */
static bool driver_unrefs;

static int offload_put(struct net_context *context)
{
	atomic_inc(&offload_puts);

	if (driver_unrefs) {
		net_context_unref(context);
		if (net_context_get_type(context) == NET_SOCK_STREAM) {
			net_context_unref(context);
		}
	}

	return 0;
}

static struct net_offload offload_api = {
	.put = offload_put,
};

static void offload_iface_init(struct net_if *iface)
{
	net_if_offload_set(iface, &offload_api);
}

static DEVICE_API(offloaded_if, offload_if_api) = {
	.iface_api.init = offload_iface_init,
};

NET_DEVICE_OFFLOAD_INIT(context_offload_test, "context_offload_test", NULL, NULL, NULL, NULL,
			CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &offload_if_api, 0);

static void native_iface_init(struct net_if *iface)
{
	static uint8_t mac[] = {0x00, 0x00, 0x5e, 0x00, 0x53, 0x01};

	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_DUMMY);
}

static int native_send(const struct device *dev, struct net_pkt *pkt)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);

	return 0;
}

static DEVICE_API(dummy, native_if_api) = {
	.iface_api.init = native_iface_init,
	.send = native_send,
};

NET_DEVICE_INIT(context_native_test, "context_native_test", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &native_if_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

static struct net_if *offload_iface(void)
{
	return NET_IF_GET(context_offload_test, 0);
}

static struct net_if *native_iface(void)
{
	return NET_IF_GET(context_native_test, 0);
}

static struct net_context *get_ctx(int type, int proto, struct net_if *iface)
{
	struct net_context *ctx = NULL;
	int ret;

	ret = net_context_get(NET_AF_INET, type, proto, &ctx);
	zassert_ok(ret, "net_context_get failed (%d)", ret);
	zassert_not_null(ctx);

	/* Like the socket layer: a TCP context is owned by both the
	 * application and the stack.
	 */
	if (proto == NET_IPPROTO_TCP) {
		net_context_ref(ctx);
	}

	net_context_set_iface(ctx, iface);

	return ctx;
}

static void assert_all_released(void)
{
	struct net_context *ctx[CONFIG_NET_MAX_CONTEXTS];

	/* Every slot and every TCP connection must be available again */
	for (int i = 0; i < ARRAY_SIZE(ctx); i++) {
		ctx[i] = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, native_iface());
		zassert_not_null(ctx[i]->tcp, "no TCP connection for context %d", i);
	}

	for (int i = 0; i < ARRAY_SIZE(ctx); i++) {
		zassert_ok(net_context_put(ctx[i]));
	}

	k_sleep(RELEASE_WAIT);
}

ZTEST(net_context_offload, test_default_iface_is_native)
{
	zassert_equal(net_if_get_default(), native_iface());
	zassert_true(net_if_is_ip_offloaded(offload_iface()));
}

/* Each TCP context on the offloaded iface must give back its connection */
ZTEST(net_context_offload, test_tcp_offloaded_no_leak)
{
	for (int i = 0; i < 2 * CONFIG_NET_MAX_CONTEXTS; i++) {
		struct net_context *ctx;

		ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, offload_iface());
		zassert_ok(net_context_put(ctx));
		k_sleep(RELEASE_WAIT);
		zassert_false(net_context_is_used(ctx), "context %d not released", i);
	}

	zassert_equal(atomic_get(&offload_puts), 2 * CONFIG_NET_MAX_CONTEXTS);

	assert_all_released();
}

/*
 * The connection is freed within net_context_put(). Should its release ever
 * be deferred to the TCP work queue, which the test thread runs above, it
 * must not disturb a context allocated right after.
 */
ZTEST(net_context_offload, test_tcp_offloaded_put_then_get)
{
	struct net_context *old_ctx, *new_ctx;
	struct tcp *new_conn;

	old_ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, offload_iface());
	zassert_ok(net_context_put(old_ctx));

	new_ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, native_iface());
	new_conn = new_ctx->tcp;
	zassert_not_null(new_conn);

	k_sleep(RELEASE_WAIT);

	zassert_true(net_context_is_used(new_ctx), "live context released");
	zassert_equal(new_ctx->tcp, new_conn, "live context lost its connection");
	zassert_equal(atomic_get(&new_ctx->refcount), 2);
	if (old_ctx != new_ctx) {
		zassert_false(net_context_is_used(old_ctx), "old context not released");
	}

	zassert_ok(net_context_put(new_ctx));
	k_sleep(RELEASE_WAIT);

	assert_all_released();
}

/* Drivers mark their offloaded contexts connected */
ZTEST(net_context_offload, test_tcp_offloaded_connected)
{
	for (int i = 0; i < 2 * CONFIG_NET_MAX_CONTEXTS; i++) {
		struct net_context *ctx;

		ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, offload_iface());
		net_context_set_state(ctx, NET_CONTEXT_CONNECTED);
		zassert_ok(net_context_put(ctx));
		zassert_false(net_context_is_used(ctx), "context %d not released", i);
	}

	assert_all_released();
}

/* Same as above, with a driver that unrefs the context in its put */
ZTEST(net_context_offload, test_tcp_offloaded_driver_unrefs)
{
	driver_unrefs = true;

	for (int i = 0; i < 2 * CONFIG_NET_MAX_CONTEXTS; i++) {
		struct net_context *old_ctx, *new_ctx;
		struct tcp *new_conn;

		old_ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, offload_iface());
		zassert_ok(net_context_put(old_ctx));

		new_ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, offload_iface());
		new_conn = new_ctx->tcp;

		k_sleep(RELEASE_WAIT);

		zassert_true(net_context_is_used(new_ctx), "live context released");
		zassert_equal(new_ctx->tcp, new_conn, "live context lost its connection");
		zassert_ok(net_context_put(new_ctx));
	}

	assert_all_released();
}

/* Native TCP contexts are not affected */
ZTEST(net_context_offload, test_tcp_native)
{
	for (int i = 0; i < 2 * CONFIG_NET_MAX_CONTEXTS; i++) {
		struct net_context *ctx;

		ctx = get_ctx(NET_SOCK_STREAM, NET_IPPROTO_TCP, native_iface());
		zassert_ok(net_context_put(ctx));
		k_sleep(RELEASE_WAIT);
		zassert_false(net_context_is_used(ctx), "context %d not released", i);
	}

	assert_all_released();
}

/* Offloaded UDP contexts have no TCP connection and are released at once */
ZTEST(net_context_offload, test_udp_offloaded)
{
	for (int i = 0; i < 2 * CONFIG_NET_MAX_CONTEXTS; i++) {
		struct net_context *ctx;

		ctx = get_ctx(NET_SOCK_DGRAM, NET_IPPROTO_UDP, offload_iface());
		zassert_is_null(ctx->tcp);
		zassert_ok(net_context_put(ctx));
		zassert_false(net_context_is_used(ctx), "context %d not released", i);
	}

	zassert_equal(atomic_get(&offload_puts), 2 * CONFIG_NET_MAX_CONTEXTS);

	assert_all_released();
}

static void reset_driver(void *fixture)
{
	ARG_UNUSED(fixture);

	driver_unrefs = false;
	atomic_set(&offload_puts, 0);
}

ZTEST_SUITE(net_context_offload, NULL, NULL, reset_driver, reset_driver, NULL);
