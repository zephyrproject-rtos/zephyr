/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define CLOSE_DELAY K_MSEC(50)
#define WAIT_MS     1000

static const struct device *const esp_uart = DEVICE_DT_GET(DT_NODELABEL(esp_uart));
static const struct device *const esp_at = DEVICE_DT_GET(DT_NODELABEL(esp_at));

static char at_line[128];
static size_t at_line_len;

static void to_driver(const char *resp)
{
	uart_emul_put_rx_data(esp_uart, (const uint8_t *)resp, strlen(resp));
}

static void at_respond(const char *line)
{
	if (strcmp(line, "AT+RST") == 0) {
		to_driver("OK\r\nready\r\n");
	} else if (strcmp(line, "AT+CIPSTAMAC?") == 0) {
		to_driver("+CIPSTAMAC:\"02:00:5e:00:53:01\"\r\nOK\r\n");
	} else if (strncmp(line, "AT+CIPSTART=0,", 14) == 0) {
		to_driver("0,CONNECT\r\nOK\r\n");
	} else {
		to_driver("OK\r\n");
	}
}

static void from_driver(const struct device *dev, size_t size, void *user_data)
{
	char c;

	ARG_UNUSED(size);
	ARG_UNUSED(user_data);

	while (uart_emul_get_tx_data(dev, (uint8_t *)&c, 1) == 1) {
		if (c == '\n' && at_line_len > 0 && at_line[at_line_len - 1] == '\r') {
			at_line[at_line_len - 1] = '\0';
			at_line_len = 0;
			at_respond(at_line);
		} else if (at_line_len < sizeof(at_line)) {
			at_line[at_line_len++] = c;
		}
	}
}

static int modem_init(void)
{
	uart_emul_callback_tx_data_ready_set(esp_uart, from_driver, NULL);

	return 0;
}

SYS_INIT(modem_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

BUILD_ASSERT(CONFIG_KERNEL_INIT_PRIORITY_DEFAULT < CONFIG_WIFI_INIT_PRIORITY);

static void link_closed_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	to_driver("0,CLOSED\r\n");
}

static K_WORK_DELAYABLE_DEFINE(link_closed_work, link_closed_handler);

static int open_link(enum net_sock_type type, enum net_ip_protocol proto)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(4242),
		.sin_addr = {{{192, 0, 2, 1}}},
	};
	struct zsock_timeval timeout = {
		.tv_sec = WAIT_MS / MSEC_PER_SEC,
	};
	int sock;

	sock = zsock_socket(NET_AF_INET, type, proto);
	zassert_true(sock >= 0, "socket failed (%d)", errno);
	zassert_ok(zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
				    sizeof(timeout)));
	zassert_ok(zsock_connect(sock, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "connect failed (%d)", errno);

	return sock;
}

static void *esp_at_setup(void)
{
	struct wifi_connect_req_params params = {
		.ssid = (const uint8_t *)"test",
		.ssid_length = 4,
		.security = WIFI_SECURITY_TYPE_NONE,
		.channel = WIFI_CHANNEL_ANY,
	};
	struct net_if *iface = net_if_lookup_by_dev(esp_at);

	zassert_true(device_is_ready(esp_at));
	zassert_not_null(iface);
	zassert_ok(net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &params, sizeof(params)));
	zassert_true(WAIT_FOR(net_if_is_up(iface), WAIT_MS * USEC_PER_MSEC, k_msleep(1)));

	return NULL;
}

ZTEST(wifi_esp_at, test_udp_link_closed_ends_poll)
{
	int sock = open_link(NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	int error = 0;
	net_socklen_t len = sizeof(error);

	k_work_schedule(&link_closed_work, CLOSE_DELAY);

	zassert_equal(zsock_poll(&pfd, 1, WAIT_MS), 1);
	zassert_true(pfd.revents & ZSOCK_POLLERR, "revents 0x%x", pfd.revents);
	zassert_ok(zsock_getsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &error, &len));
	zassert_equal(error, ENOTCONN, "error %d", error);

	zassert_ok(zsock_close(sock));
}

ZTEST(wifi_esp_at, test_udp_link_closed_ends_recv)
{
	int sock = open_link(NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	uint8_t buf[1];

	k_work_schedule(&link_closed_work, CLOSE_DELAY);

	zassert_equal(zsock_recv(sock, buf, sizeof(buf), 0), -1);
	zassert_equal(errno, ENOTCONN, "errno %d", errno);
	zassert_equal(zsock_recv(sock, buf, sizeof(buf), ZSOCK_MSG_DONTWAIT), -1);
	zassert_equal(errno, EAGAIN, "errno %d", errno);

	zassert_ok(zsock_close(sock));
}

ZTEST(wifi_esp_at, test_tcp_link_closed_ends_stream)
{
	int sock = open_link(NET_SOCK_STREAM, NET_IPPROTO_TCP);
	struct zsock_pollfd pfd = {
		.fd = sock,
		.events = ZSOCK_POLLIN,
	};
	uint8_t buf[1];

	k_work_schedule(&link_closed_work, CLOSE_DELAY);

	zassert_equal(zsock_poll(&pfd, 1, WAIT_MS), 1);
	zassert_equal(pfd.revents, ZSOCK_POLLIN | ZSOCK_POLLHUP, "revents 0x%x", pfd.revents);
	zassert_ok(zsock_recv(sock, buf, sizeof(buf), 0));

	zassert_ok(zsock_close(sock));
}

ZTEST_SUITE(wifi_esp_at, NULL, esp_at_setup, NULL, NULL, NULL);
