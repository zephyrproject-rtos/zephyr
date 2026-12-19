/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_NET_TCP_SRC_TCP_TEST_H_
#define TESTS_NET_TCP_SRC_TCP_TEST_H_

#include <zephyr/net/net_pkt.h>

/* When set, every packet sent on the test interface goes to this hook
 * instead of the scripted peer of the net_tcp suite. A return value of 0
 * means the packet was sent, and the interface releases it.
 */
extern int (*tcp_test_tx_hook)(struct net_pkt *pkt);

#endif /* TESTS_NET_TCP_SRC_TCP_TEST_H_ */
