/**
 * @file
 * @brief IGMP definitions
 * This is not to be included by the application.
 */

/*
 * Copyright (c) 2024 Basalte bv
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __IGMP_H
#define __IGMP_H

#include <zephyr/net/net_core.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>

#define IGMPV3_MODE_IS_INCLUDE        0x01
#define IGMPV3_MODE_IS_EXCLUDE        0x02
#define IGMPV3_CHANGE_TO_INCLUDE_MODE 0x03
#define IGMPV3_CHANGE_TO_EXCLUDE_MODE 0x04
#define IGMPV3_ALLOW_NEW_SOURCES      0x05
#define IGMPV3_BLOCK_OLD_SOURCES      0x06

/**
 * @brief Max Resp Time of a Membership Query in milliseconds
 *
 * @param code Max Resp Code of the query
 * @param igmpv3 Decode the exponential IGMPv3 form of codes 128 and above
 *
 * @return Max Resp Time in milliseconds, 10 seconds for a code of 0.
 */
uint32_t net_ipv4_igmp_max_resp_time(uint8_t code, bool igmpv3);

/**
 * @brief Validate the header of a received IGMP message.
 * @param pkt Network packet, with the cursor at the IGMP header. The cursor
 * is moved behind the header.
 * @param igmp_access Data access for the IGMP header.
 * @return IGMP header, NULL if the message has to be dropped.
 */
struct net_igmp_hdr *net_ipv4_igmp_input(struct net_pkt *pkt,
					 struct net_pkt_data_access *igmp_access);

/**
 * @brief Process a received IGMP message.
 * @param pkt Network packet validated by net_ipv4_igmp_input().
 * @param ip_hdr IPv4 header of the packet.
 * @param igmp_hdr IGMP header returned by net_ipv4_igmp_input().
 * @return NET_OK if the packet was consumed, NET_DROP otherwise.
 */
enum net_verdict net_ipv4_igmp_process(struct net_pkt *pkt, struct net_ipv4_hdr *ip_hdr,
				       struct net_igmp_hdr *igmp_hdr);

#endif /* __IGMP_H */
