/*
 * Copyright (c) 2020 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Zperf sample.
 */
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/net/net_config.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/zperf.h>

LOG_MODULE_REGISTER(zperf, CONFIG_NET_ZPERF_LOG_LEVEL);

#ifdef CONFIG_NET_LOOPBACK_SIMULATE_PACKET_DROP
#include <zephyr/net/loopback.h>
#endif

#if defined(CONFIG_USB_DEVICE_STACK_NEXT)
#include <sample_usbd.h>
#endif

#if defined(CONFIG_USB_HOST_STACK)
USBH_CONTROLLER_DEFINE(zperf_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));
#endif

#if defined(CONFIG_NET_HOTPLUG) && defined(CONFIG_ETH_NET_IF_NO_AUTO_START)
#define ZPERF_HOTPLUG
#endif

#if defined(ZPERF_HOTPLUG)
static struct net_mgmt_event_callback registered_cb;
static struct net_mgmt_event_callback up_cb;
static struct net_mgmt_event_callback unregistering_cb;
static struct net_if *hotplug_iface;

/* Name prefixes of the interfaces that this sample handles */
static const char *const hotplug_names[] = {
#if defined(CONFIG_USBH_CDC_ECM_CLASS)
	CONFIG_USBH_CDC_ECM_ETH_DRV_NAME,
#endif
};

static bool is_hotplug_iface(struct net_if *iface)
{
	const char *name = net_if_get_device(iface)->name;

	for (size_t i = 0; i < ARRAY_SIZE(hotplug_names); i++) {
		if (strncmp(name, hotplug_names[i],
			    strlen(hotplug_names[i])) == 0) {
			return true;
		}
	}

	return false;
}

static void registered_handler(struct net_mgmt_event_callback *cb,
			       uint64_t mgmt_event,
			       struct net_if *iface)
{
	int err;

	ARG_UNUSED(cb);
	ARG_UNUSED(mgmt_event);

	if (!is_hotplug_iface(iface)) {
		return;
	}

	/* The interface may be unregistered again when the event arrives. */
	if (!net_if_is_registered(iface)) {
		return;
	}

	hotplug_iface = iface;

	err = net_if_up(iface);
	if (err != 0) {
		LOG_ERR("Failed to bring interface %d up: %d",
			net_if_get_by_iface(iface), err);
	}
}

static void up_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
		       struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(mgmt_event);

	if (iface != hotplug_iface || !net_if_is_registered(iface)) {
		return;
	}

	/* net_config does not set up an interface that is not running yet.
	 * Do not wait here, the handler must not block.
	 */
	(void)net_config_init_by_iface(iface, "Initializing network", 0, 0);
}

static void unregistering_handler(struct net_mgmt_event_callback *cb,
				  uint64_t mgmt_event,
				  struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(mgmt_event);

	if (iface != hotplug_iface) {
		return;
	}

	hotplug_iface = NULL;

	LOG_INF("Interface %d unregistering", net_if_get_by_iface(iface));

	/* The servers are bound to the addresses that the interface releases. */
	if (IS_ENABLED(CONFIG_NET_ZPERF_SERVER)) {
		(void)zperf_tcp_download_stop();
		(void)zperf_udp_download_stop();
	}
}
#endif /* ZPERF_HOTPLUG */

#if defined(CONFIG_ZPERF_LOOPBACK_SELFTEST)
#include <zephyr/fatal.h>
#include <zephyr/net/net_ip.h>

#define SELFTEST_PORT        CONFIG_ZPERF_LOOPBACK_SELFTEST_PORT
#define SELFTEST_DURATION_MS CONFIG_ZPERF_LOOPBACK_SELFTEST_DURATION_MS
#define SELFTEST_PACKET_SIZE CONFIG_ZPERF_LOOPBACK_SELFTEST_PACKET_SIZE
#define SELFTEST_RATE_KBPS   CONFIG_ZPERF_LOOPBACK_SELFTEST_RATE_KBPS
#define SELFTEST_FRAG_PACKET_SIZE CONFIG_ZPERF_LOOPBACK_SELFTEST_FRAG_PACKET_SIZE
#define SELFTEST_ONLY        CONFIG_ZPERF_LOOPBACK_SELFTEST_ONLY

/* Non-default socket priority applied to every upload so that, when more than
 * one traffic class is configured, traffic is routed through the per-traffic-
 * class threads (net_tc.c) instead of the caller's context. Set to -1 (i.e. do
 * not set SO_PRIORITY) when priority support is not compiled in.
 */
#if defined(CONFIG_NET_CONTEXT_PRIORITY)
#define SELFTEST_PRIORITY NET_PRIORITY_VI
#else
#define SELFTEST_PRIORITY (-1)
#endif

/* Loopback addresses used for both the server bind and the client connect.
 * The loopback driver assigns 127.0.0.1 and ::1 to the loopback interface, so
 * both are valid local endpoints.
 */
#define SELFTEST_IPV4_ADDR   "127.0.0.1"
#define SELFTEST_IPV6_ADDR   "::1"

/* When the configured rate is 0 (unlimited), the runner picks a rate high
 * enough that the per-packet pacing delay in the UDP uploader rounds down to
 * zero, so the client sends as fast as the (virtual) CPU allows. The computed
 * rate (in kbps) is stored in a uint32_t field, so it must fit; the math below
 * is done in 64-bit to avoid an intermediate overflow. This bounds the usable
 * packet size at roughly 500 kB, far above any realistic MTU.
 */
BUILD_ASSERT(((uint64_t)SELFTEST_PACKET_SIZE * 8U * 1000000U) / 1024U + 1U <=
		     UINT32_MAX,
	     "Unlimited-rate loopback selftest packet size overflows rate_kbps");
BUILD_ASSERT(((uint64_t)SELFTEST_FRAG_PACKET_SIZE * 8U * 1000000U) / 1024U + 1U <=
		     UINT32_MAX,
	     "Unlimited-rate loopback selftest frag packet size overflows rate_kbps");

static void selftest_session_cb(enum zperf_status status,
				struct zperf_results *result,
				void *user_data)
{
	ARG_UNUSED(status);
	ARG_UNUSED(result);
	ARG_UNUSED(user_data);
}

/* Fill a socket address with the loopback endpoint for the given family. */
static void selftest_fill_addr(struct net_sockaddr *addr, int family)
{
	if (family == NET_AF_INET6) {
		struct net_sockaddr_in6 *a6 = net_sin6(addr);

		memset(a6, 0, sizeof(*a6));
		a6->sin6_family = NET_AF_INET6;
		a6->sin6_port = net_htons(SELFTEST_PORT);
		(void)net_addr_pton(NET_AF_INET6, SELFTEST_IPV6_ADDR,
				    &a6->sin6_addr);
	} else {
		struct net_sockaddr_in *a4 = net_sin(addr);

		memset(a4, 0, sizeof(*a4));
		a4->sin_family = NET_AF_INET;
		a4->sin_port = net_htons(SELFTEST_PORT);
		(void)net_addr_pton(NET_AF_INET, SELFTEST_IPV4_ADDR,
				    &a4->sin_addr);
	}
}

static void selftest_fill_upload(struct zperf_upload_params *param, int family,
				 uint32_t packet_size, bool tcp_nodelay)
{
	uint32_t rate_kbps = SELFTEST_RATE_KBPS;

	if (rate_kbps == 0U) {
		/* Force packet_duration_us == 0, i.e. no pacing. Compute in
		 * 64-bit to avoid overflowing the intermediate product for
		 * near-MTU packet sizes, then store the (small enough) result.
		 */
		rate_kbps = (uint32_t)(((uint64_t)packet_size * 8U *
					1000000U) / 1024U + 1U);
	}

	memset(param, 0, sizeof(*param));
	selftest_fill_addr(net_sad(&param->peer_addr_storage), family);
	param->duration_ms = SELFTEST_DURATION_MS;
	param->packet_size = packet_size;
	param->rate_kbps = rate_kbps;
	param->unix_offset_us = (uint64_t)k_uptime_get() * USEC_PER_MSEC;
	param->options.priority = SELFTEST_PRIORITY;
	param->options.tcp_nodelay = tcp_nodelay ? 1 : 0;
}

/* Machine-parseable throughput line for the twister console harness. */
static void selftest_report(const char *proto, struct zperf_results *res)
{
	uint64_t kbps = 0U;

	if (res->client_time_in_us != 0U) {
		kbps = ((uint64_t)res->nb_packets_sent *
			(uint64_t)res->packet_size * 8U * USEC_PER_SEC) /
		       ((uint64_t)res->client_time_in_us * 1000U);
	}

	printk("ZPERF-RESULT %s_mbps=%u.%03u\n", proto,
	       (uint32_t)(kbps / 1000U), (uint32_t)(kbps % 1000U));

	/* The payload byte count and the elapsed time behind the throughput
	 * figure above, which a profiler needs to normalise a run into
	 * instructions per byte.
	 *
	 * Only the single-transfer builds a profiler drives print it. printk()
	 * is routed through the deferred logging subsystem here
	 * (CONFIG_LOG_PRINTK), and its buffer is small enough that one more
	 * message per transfer can push an earlier ZPERF-RESULT line out of it,
	 * losing a metric from the throughput recording. SELFTEST_ONLY is a
	 * string literal, so this whole block folds away when no single
	 * transfer is selected, leaving the default build untouched.
	 *
	 * The separate ZPERF-INFO prefix matters too: the regression helper
	 * reports a key present on only one side of a comparison as missing and
	 * fails, so these must stay out of the recorded ZPERF-RESULT namespace.
	 */
	if (SELFTEST_ONLY[0] != '\0') {
		printk("ZPERF-INFO %s_bytes=%llu %s_us=%llu\n", proto,
		       (unsigned long long)res->nb_packets_sent *
		       (unsigned long long)res->packet_size,
		       proto, (unsigned long long)res->client_time_in_us);
	}
}

/* Set once a transfer matches CONFIG_ZPERF_LOOPBACK_SELFTEST_ONLY. */
static bool selftest_only_matched;

/* Whether the transfer reported under the given label is selected by
 * CONFIG_ZPERF_LOOPBACK_SELFTEST_ONLY. An empty setting selects every transfer,
 * a setting matching no label selects none.
 */
static bool selftest_selected(const char *label)
{
	if (SELFTEST_ONLY[0] == '\0') {
		return true;
	}

	if (strcmp(SELFTEST_ONLY, label) != 0) {
		return false;
	}

	selftest_only_matched = true;

	return true;
}

static int selftest_run_udp(int family, const char *label, uint32_t packet_size)
{
	struct zperf_download_params dl = { .port = SELFTEST_PORT };
	struct zperf_upload_params ul;
	struct zperf_results res = { 0 };
	int ret;

	if (!selftest_selected(label)) {
		return 0;
	}

	/* Bind the receiver to the loopback address so the client can reach it
	 * (in particular ::1, which is not the interface's default address).
	 */
	selftest_fill_addr(&dl.addr, family);

	ret = zperf_udp_download(&dl, selftest_session_cb, NULL);
	if (ret < 0) {
		return ret;
	}

	selftest_fill_upload(&ul, family, packet_size, false);
	ret = zperf_udp_upload(&ul, &res);
	(void)zperf_udp_download_stop();
	if (ret < 0) {
		return ret;
	}

	selftest_report(label, &res);

	return 0;
}

static int selftest_run_tcp(int family, const char *label, bool tcp_nodelay)
{
	struct zperf_download_params dl = { .port = SELFTEST_PORT };
	struct zperf_upload_params ul;
	struct zperf_results res = { 0 };
	int ret;

	if (!selftest_selected(label)) {
		return 0;
	}

	selftest_fill_addr(&dl.addr, family);

	ret = zperf_tcp_download(&dl, selftest_session_cb, NULL);
	if (ret < 0) {
		return ret;
	}

	selftest_fill_upload(&ul, family, SELFTEST_PACKET_SIZE, tcp_nodelay);
	ret = zperf_tcp_upload(&ul, &res);
	(void)zperf_tcp_download_stop();
	if (ret < 0) {
		return ret;
	}

	selftest_report(label, &res);

	return 0;
}

/* Whether the extra, intentionally-fragmenting UDP run should be performed for
 * the given family (needs the matching IP fragmentation support compiled in).
 */
static bool selftest_frag_enabled(int family)
{
	if (family == NET_AF_INET6) {
		return IS_ENABLED(CONFIG_NET_IPV6_FRAGMENT);
	}

	return IS_ENABLED(CONFIG_NET_IPV4_FRAGMENT);
}

static void selftest_run_family(int family, const char *udp_label,
				const char *udp_frag_label,
				const char *tcp_label,
				const char *tcp_nodelay_label)
{
	int ret;

	ret = selftest_run_udp(family, udp_label, SELFTEST_PACKET_SIZE);
	if (ret < 0) {
		printk("ZPERF-RESULT %s_mbps=error(%d)\n", udp_label, ret);
	}

	/* Oversized datagram: forces IP fragmentation on TX and reassembly on
	 * RX. Only meaningful when fragmentation is compiled in.
	 */
	if (selftest_frag_enabled(family)) {
		ret = selftest_run_udp(family, udp_frag_label,
				       SELFTEST_FRAG_PACKET_SIZE);
		if (ret < 0) {
			printk("ZPERF-RESULT %s_mbps=error(%d)\n",
			       udp_frag_label, ret);
		}
	}

	ret = selftest_run_tcp(family, tcp_label, false);
	if (ret < 0) {
		printk("ZPERF-RESULT %s_mbps=error(%d)\n", tcp_label, ret);
	}

	/* Same transfer with Nagle disabled to cover the TCP_NODELAY send path. */
	ret = selftest_run_tcp(family, tcp_nodelay_label, true);
	if (ret < 0) {
		printk("ZPERF-RESULT %s_mbps=error(%d)\n", tcp_nodelay_label,
		       ret);
	}
}

static void run_loopback_selftest(void)
{
	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		selftest_run_family(NET_AF_INET, "udp4", "udp4_frag", "tcp4",
				    "tcp4_nodelay");
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		selftest_run_family(NET_AF_INET6, "udp6", "udp6_frag", "tcp6",
				    "tcp6_nodelay");
	}

	/* A setting that names no transfer built into this image would
	 * otherwise end the run without a single result line.
	 */
	if (SELFTEST_ONLY[0] != '\0' && !selftest_only_matched) {
		printk("ZPERF-RESULT %s_mbps=error(%d)\n", SELFTEST_ONLY, -ENOENT);
	}

	printk("ZPERF-DONE\n");

	if (IS_ENABLED(CONFIG_ZPERF_LOOPBACK_SELFTEST_HALT_ON_DONE)) {
		/* Let the console drain before the machine goes away. The sleep
		 * costs no instructions: the CPU halts and, under QEMU icount,
		 * virtual time warps to the next timer event.
		 */
		k_sleep(K_MSEC(50));
		k_fatal_halt(K_ERR_KERNEL_PANIC);
	}
}
#endif /* CONFIG_ZPERF_LOOPBACK_SELFTEST */

int main(void)
{
#if defined(CONFIG_USB_DEVICE_STACK_NEXT)
	struct usbd_context *sample_usbd;
	int err;

	sample_usbd = sample_usbd_init_device(NULL);
	if (sample_usbd == NULL) {
		return -ENODEV;
	}

	err = usbd_enable(sample_usbd);
	if (err) {
		return err;
	}

	(void)net_config_init_app(NULL, "Initializing network");
#endif /* CONFIG_USB_DEVICE_STACK_NEXT */

#if defined(ZPERF_HOTPLUG)
	net_mgmt_init_event_callback(&registered_cb, registered_handler,
				     NET_EVENT_IF_REGISTERED);
	net_mgmt_add_event_callback(&registered_cb);
	net_mgmt_init_event_callback(&up_cb, up_handler, NET_EVENT_IF_UP);
	net_mgmt_add_event_callback(&up_cb);
	net_mgmt_init_event_callback(&unregistering_cb, unregistering_handler,
				     NET_EVENT_IF_UNREGISTERING);
	net_mgmt_add_event_callback(&unregistering_cb);
#endif /* ZPERF_HOTPLUG */

#if defined(CONFIG_USB_HOST_STACK)
	int err;

	err = usbh_init(&zperf_uhs_ctx);
	if (err != 0) {
		return err;
	}

	err = usbh_enable(&zperf_uhs_ctx);
	if (err != 0) {
		return err;
	}
#endif /* CONFIG_USB_HOST_STACK */

#ifdef CONFIG_NET_LOOPBACK_SIMULATE_PACKET_DROP
	loopback_set_packet_drop_ratio(1);
#endif

	if (net_if_get_default() == NULL) {
		LOG_ERR("No network interface to work with");
		return -ENODEV;
	}

#if defined(CONFIG_NET_DHCPV4) && !defined(CONFIG_NET_CONFIG_SETTINGS)
	net_dhcpv4_start(net_if_get_default());
#endif

#if defined(CONFIG_ZPERF_LOOPBACK_SELFTEST)
	run_loopback_selftest();
#endif /* CONFIG_ZPERF_LOOPBACK_SELFTEST */

	return 0;
}
