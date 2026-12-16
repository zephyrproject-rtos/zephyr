/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_NET_SOCKET_ZEROCOPY_COMMON_H_
#define ZEPHYR_TESTS_NET_SOCKET_ZEROCOPY_COMMON_H_

#include <zephyr/net/socket.h>

#define NOTIF_COUNT CONFIG_NET_SOCKETS_ZEROCOPY_NOTIF_COUNT

/* Length of the ancillary data of a notification, by socket family */
#define EE_LEN_V4     (sizeof(struct net_sock_extended_err) + sizeof(struct net_sockaddr_in))
#define EE_LEN_V6     (sizeof(struct net_sock_extended_err) + sizeof(struct net_sockaddr_in6))
#define EE_LEN_PACKET sizeof(struct net_sock_extended_err)

struct notif_read {
	struct net_sock_extended_err ee;
	uint8_t offender[sizeof(struct net_sockaddr_in6)];
	int level;
	int type;
	size_t cmsg_len;
	size_t controllen;
	int flags;
	net_socklen_t namelen;
};

struct net_context *sock_ctx(int sock);

/* Notifications that are not in use */
int count_free_notifs(void);

/* Read one notification. Returns what recvmsg() returned, the rest is in r */
ssize_t read_notif(int sock, size_t controllen, struct notif_read *r);

void expect_empty(int sock);
void expect_notif(int sock, uint32_t lo, uint32_t hi, bool copied);

int udp_socket(net_sa_family_t family);
int set_zerocopy(int sock, int val);
int poll_one(int sock, short events, int timeout, short *revents);

#endif /* ZEPHYR_TESTS_NET_SOCKET_ZEROCOPY_COMMON_H_ */
