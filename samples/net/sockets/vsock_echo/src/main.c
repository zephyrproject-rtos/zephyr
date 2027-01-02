/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/vsock.h>

#define ECHO_PORT   1234U
#define MAX_CLIENTS (CONFIG_ZVFS_POLL_MAX - 1)

static struct zsock_pollfd fds[MAX_CLIENTS + 1];

static void add_client(int fd)
{
	for (int i = 1; i < ARRAY_SIZE(fds); i++) {
		if (fds[i].fd < 0) {
			fds[i].fd = fd;
			fds[i].events = ZSOCK_POLLIN;
			return;
		}
	}

	printk("too many clients\n");
	(void)zsock_close(fd);
}

static void serve_client(struct zsock_pollfd *pfd)
{
	static uint8_t buf[1024];
	ssize_t len;
	ssize_t sent;

	len = zsock_recv(pfd->fd, buf, sizeof(buf), 0);
	if (len <= 0) {
		printk("client %d closed (%d)\n", pfd->fd, len == 0 ? 0 : errno);
		(void)zsock_close(pfd->fd);
		pfd->fd = -1;
		return;
	}

	for (ssize_t off = 0; off < len; off += sent) {
		sent = zsock_send(pfd->fd, &buf[off], len - off, 0);
		if (sent < 0) {
			printk("send to %d failed: %d\n", pfd->fd, errno);
			break;
		}
	}
}

int main(void)
{
	struct net_sockaddr_vm addr = {
		.svm_family = NET_AF_VSOCK,
		.svm_cid = NET_VMADDR_CID_ANY,
		.svm_port = ECHO_PORT,
	};
	int fd;

	fd = zsock_socket(NET_AF_VSOCK, NET_SOCK_STREAM, 0);
	if (fd < 0) {
		printk("socket failed: %d\n", errno);
		return 0;
	}

	if (zsock_bind(fd, (struct net_sockaddr *)&addr, sizeof(addr)) < 0 ||
	    zsock_listen(fd, MAX_CLIENTS) < 0) {
		printk("cannot listen: %d\n", errno);
		return 0;
	}

	printk("vsock echo server listening on port %u\n", ECHO_PORT);

	fds[0].fd = fd;
	fds[0].events = ZSOCK_POLLIN;
	for (int i = 1; i < ARRAY_SIZE(fds); i++) {
		fds[i].fd = -1;
	}

	for (;;) {
		if (zsock_poll(fds, ARRAY_SIZE(fds), -1) < 0) {
			printk("poll failed: %d\n", errno);
			return 0;
		}

		if ((fds[0].revents & ZSOCK_POLLIN) != 0) {
			struct net_sockaddr_vm peer;
			net_socklen_t peer_len = sizeof(peer);
			int client;

			client = zsock_accept(fd, (struct net_sockaddr *)&peer, &peer_len);
			if (client < 0) {
				printk("accept failed: %d\n", errno);
			} else {
				printk("connection from %u:%u\n", peer.svm_cid, peer.svm_port);
				add_client(client);
			}
		}

		for (int i = 1; i < ARRAY_SIZE(fds); i++) {
			if (fds[i].fd >= 0 && fds[i].revents != 0) {
				serve_client(&fds[i]);
			}
		}
	}

	return 0;
}
