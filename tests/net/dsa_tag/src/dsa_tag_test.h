/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_NET_DSA_TAG_SRC_DSA_TAG_TEST_H_
#define TESTS_NET_DSA_TAG_SRC_DSA_TAG_TEST_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/util.h>

/* The ports of the switch in the devicetree. No port has a number in between. */
#define PORT_USER_FIRST 0
#define PORT_USER_LAST  4
#define PORT_CPU        5

/* Size of a buffer of a packet, with a size to test with for buffers that have none */
#define BUF_SIZE COND_CODE_1(CONFIG_NET_BUF_FIXED_DATA_SIZE, (CONFIG_NET_BUF_DATA_SIZE), (128))

/* The last frame the conduit was asked to send */
struct conduit_data {
	uint8_t frame[NET_ETH_MAX_FRAME_SIZE];
	size_t frame_len;
};

extern struct conduit_data conduit_sent;

struct net_if *conduit_iface(void);

/* The device of a port of the switch, NULL without such a port */
const struct device *port_dev(uint8_t port);

/* Fill a frame with bytes that are never zero, behind its addresses */
void fill_frame(uint8_t *frame, size_t len, const uint8_t *dst);

/*
 * A packet as the conduit receives it: a frame of len bytes and what the switch has added
 * behind it, followed by spare bytes of buffers that the packet does not use.
 */
struct net_pkt *recv_pkt(size_t len, const uint8_t *tail, size_t tail_len, size_t spare);

#endif /* TESTS_NET_DSA_TAG_SRC_DSA_TAG_TEST_H_ */
