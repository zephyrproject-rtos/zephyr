.. _net_pkt_filter_interface:

Network Packet Filtering
########################

.. contents::
    :local:
    :depth: 2

Overview
********

The Network Packet Filtering facility provides the infrastructure to
construct custom rules for accepting and/or denying packet transmission
and reception. It also allows to modify the priority of incoming
network packets. This can be used to create a basic firewall, control network
traffic, etc.

The :kconfig:option:`CONFIG_NET_PKT_FILTER` must be set in order to enable the
relevant APIs.

Both the transmission and reception paths may have a list of filter rules.
Each rule is made of a set of conditions and a packet outcome. Every packet
is subjected to the conditions attached to a rule. When all the conditions
for a given rule are true then the packet outcome is immediately determined
as specified by the current rule and no more rules are considered. If one
condition is false then the next rule in the list is considered.

Packet outcome is either ``NET_OK`` to accept the packet, ``NET_DROP`` to
drop it or ``NET_CONTINUE`` to modify its priority on the fly.

When the outcome is ``NET_CONTINUE`` the priority is updated but the final
outcome is not yet determined and processing continues. If all conditions of
multiple rules are true, then the packet gets the priority of the rule last
considered.

A rule is represented by a :c:struct:`npf_rule` object. It can be inserted to,
appended to or removed from a rule list contained in a
:c:struct:`npf_rule_list` object using :c:func:`npf_insert_rule()`,
:c:func:`npf_append_rule()`, and :c:func:`npf_remove_rule()`.

There are different sets of rules for different layers in the network stack.
Some of the rules are applied for L2 layer like Ethernet, and some for L3 layer
where IPv4 or IPv6 protocol is handled. The ``local_in`` rules are for matching
the UDP, TCP, ICMPv4, ICMPv6 and IGMP packets that are delivered to this host. They are applied
after the IP headers have been processed and a fragmented packet has been reassembled.
The rule support for different layers can be controlled by relevant Kconfig options
mentioned below.

* ``npf_send_rules`` is a rule list applied to outgoing packets in L2 layer
* ``npf_recv_rules`` is a rule list applied to incoming packets in L2 layer
* ``npf_ipv4_recv_rules`` is a rule list applied for incoming IPv4 packets. Can be
  enabled or disabled by :kconfig:option:`CONFIG_NET_PKT_FILTER_IPV4_HOOK` option.
* ``npf_ipv6_recv_rules`` is a rule list applied for incoming IPv6 packets. Can be
  enabled or disabled by :kconfig:option:`CONFIG_NET_PKT_FILTER_IPV6_HOOK` option.
* ``npf_local_in_recv_rules`` is a rule list applied for incoming UDP, TCP, ICMPv4, ICMPv6 and
  IGMP packets that are delivered to this host.
  Can be enabled or disabled by :kconfig:option:`CONFIG_NET_PKT_FILTER_LOCAL_IN_HOOK` option.

If a filter rule list is empty then ``NET_OK`` is assumed. If a non-empty
rule list runs to the end then ``NET_DROP`` is assumed. However it is
recommended to always terminate a non-empty rule list with an explicit
default termination rule, either ``npf_default_ok`` or ``npf_default_drop``.

Rule conditions are represented by a :c:struct:`npf_test`. This structure
can be embedded into a larger structure when a specific condition requires
extra test data. It is up to the test function for such conditions to
retrieve the outer structure from the provided ``npf_test`` structure pointer.

Convenience macros are provided in :zephyr_file:`include/zephyr/net/net_pkt_filter.h`
to statically define condition instances for various conditions, and
:c:macro:`NPF_RULE()` and :c:macro:`NPF_PRIORITY()` to create a rule instance
with an immediate outcome or a priority change.

See also :zephyr:code-sample:`net-pkt-filter` sample for an example of how to create and
manage packet filters. The network shell has a ``net filter`` command that can be used
to see the installed rules at runtime.

Examples
********

Here's an example usage:

.. code-block:: c

    static NPF_SIZE_MAX(maxsize_200, 200);
    static NPF_ETH_TYPE_MATCH(ip_packet, NET_ETH_PTYPE_IP);

    static NPF_RULE(small_ip_pkt, NET_OK, ip_packet, maxsize_200);

    void install_my_filter(void)
    {
        npf_insert_recv_rule(&npf_default_drop);
        npf_insert_recv_rule(&small_ip_pkt);
    }

The above would accept IP packets that are 200 bytes or smaller, and drop
all other packets.

Another (less efficient) way to achieve the same result could be:

.. code-block:: c

    static NPF_SIZE_MIN(minsize_201, 201);
    static NPF_ETH_TYPE_UNMATCH(not_ip_packet, NET_ETH_PTYPE_IP);

    static NPF_RULE(reject_big_pkts, NET_DROP, minsize_201);
    static NPF_RULE(reject_non_ip, NET_DROP, not_ip_packet);

    void install_my_filter(void) {
        npf_append_recv_rule(&reject_big_pkts);
        npf_append_recv_rule(&reject_non_ip);
        npf_append_recv_rule(&npf_default_ok);
    }

The Ethernet conditions read the Ethernet header of a received frame, which only
the packets of an interface with the :c:enumerator:`NET_L2_ETHERNET_FRAMES` L2
flag have. The Ethernet L2 sets it, and so do the VLAN and bridge interfaces on
top of it. Another L2, or a virtual interface that carries Ethernet frames, such
as an L2 tunnel, sets the flag to declare the same framing. For the packets of
other interfaces, such as the loopback, PPP or OpenThread one, neither the match
nor the unmatch variant of an Ethernet condition is true. The second example
therefore accepts these packets, while the first one drops them with its default
rule. A rule with an interface condition, such as :c:macro:`NPF_IFACE_UNMATCH`,
can accept them in the first example.

The send rules are applied to most packets before the Ethernet L2 builds their
header. Only the frame of a raw packet socket and a frame that a bridge forwards
have it already. For any other packet the Ethernet conditions use what the L2
will write into the header: the type of the packet, a VLAN header if the packet
is tagged, its link layer source address, and the destination that the L2 maps a
multicast or a broadcast packet to or that the packet already has. An IPv4
unicast packet gets its destination from ARP only after the send rules, so with
ARP enabled neither variant of a destination condition is true for it.

This example assigns priorities to different network traffic. It gives network
control priority (``NET_PRIORITY_NC``) to the ``ptp`` packets, critical
applications priority (``NET_PRIORITY_CA``) to the internet traffic of version
6, excellent effort (``NET_PRIORITY_EE``) for internet protocol version 4
traffic, and the lowest background priority (``NET_PRIORITY_BK``) to ``lldp``
and ``arp``.

Priority rules are only really useful if multiple traffic class queues are
enabled in the project configuration :kconfig:option:`CONFIG_NET_TC_RX_COUNT`.
The mapping from the priority of the packet to the traffic class queue is in
accordance with the standard 802.1Q and depends on the
:kconfig:option:`CONFIG_NET_TC_RX_COUNT`.

.. code-block:: c

    static NPF_ETH_TYPE_MATCH(is_arp, NET_ETH_PTYPE_ARP);
    static NPF_ETH_TYPE_MATCH(is_lldp, NET_ETH_PTYPE_LLDP);
    static NPF_ETH_TYPE_MATCH(is_ptp, NET_ETH_PTYPE_PTP);
    static NPF_ETH_TYPE_MATCH(is_ipv4, NET_ETH_PTYPE_IP);
    static NPF_ETH_TYPE_MATCH(is_ipv6, NET_ETH_PTYPE_IPV6);

    static NPF_PRIORITY(priority_bk, NET_PRIORITY_BK, is_arp, is_lldp);
    static NPF_PRIORITY(priority_ee, NET_PRIORITY_EE, is_ipv4);
    static NPF_PRIORITY(priority_ca, NET_PRIORITY_CA, is_ipv6);
    static NPF_PRIORITY(priority_nc, NET_PRIORITY_NC, is_ptp);

    void install_my_filter(void) {
        npf_append_recv_rule(&priority_bk);
        npf_append_recv_rule(&priority_ee);
        npf_append_recv_rule(&priority_ca);
        npf_append_recv_rule(&priority_nc);
        npf_append_recv_rule(&npf_default_ok);
    }

The UDP and TCP port conditions match a UDP datagram or a TCP segment by its source or
destination port. They are for the ``local_in`` rules, so
:kconfig:option:`CONFIG_NET_PKT_FILTER_LOCAL_IN_HOOK` needs to be enabled. The conditions are
stateless: a rule list that only accepts packets to the ports the device serves also drops the
answers to the connections the device opens itself, which arrive with the port of the remote
service as source port.

This example accepts CoAP requests, the answers of DNS servers and ICMP, and drops every
other UDP and TCP packet:

.. code-block:: c

    static NPF_UDP_DST_PORT_MATCH(to_coap_server, 5683);
    static NPF_UDP_SRC_PORT_MATCH(from_dns_server, 53);
    static NPF_ICMPV4_MATCH(is_icmpv4);
    static NPF_ICMPV6_MATCH(is_icmpv6);

    static NPF_RULE(accept_coap, NET_OK, to_coap_server);
    static NPF_RULE(accept_dns, NET_OK, from_dns_server);
    static NPF_RULE(accept_icmpv4, NET_OK, is_icmpv4);
    static NPF_RULE(accept_icmpv6, NET_OK, is_icmpv6);

    void install_my_filter(void) {
        npf_append_local_in_recv_rule(&accept_coap);
        npf_append_local_in_recv_rule(&accept_dns);
        npf_append_local_in_recv_rule(&accept_icmpv4);
        npf_append_local_in_recv_rule(&accept_icmpv6);
        npf_append_local_in_recv_rule(&npf_default_drop);
    }

The TCP flags condition matches a TCP segment by the flags of its header: of the flags in a
mask, exactly the given ones have to be set. With the mask ``SYN | ACK`` and the flag ``SYN`` it
is true for the segment that requests a connection and for no other segment, which a rule list
can use to tell new connections from the packets of the connections the device opened itself.

This example accepts the connections to an HTTP server, drops the other connection requests,
and accepts all other TCP segments, so that the device can still open connections:

.. code-block:: c

    static NPF_TCP_DST_PORT_MATCH(to_http_server, 80);
    static NPF_TCP_FLAGS_MATCH(is_connection_request,
                               NPF_TCP_FLAG_SYN | NPF_TCP_FLAG_ACK, NPF_TCP_FLAG_SYN);

    static NPF_RULE(accept_http, NET_OK, to_http_server);
    static NPF_RULE(drop_connection_request, NET_DROP, is_connection_request);

    void install_my_filter(void) {
        npf_append_local_in_recv_rule(&accept_http);
        npf_append_local_in_recv_rule(&drop_connection_request);
        npf_append_local_in_recv_rule(&npf_default_ok);
    }

The ICMP conditions match the ICMPv4 or ICMPv6 messages, either of any type or of one type.
They are for the ``local_in`` rules as well. The message types are defined in
:zephyr_file:`include/zephyr/net/icmp.h`.

This example answers ping requests from one host only and ignores router advertisements,
which is useful on a network where no router is expected to configure the device:

.. code-block:: c

    static struct net_in_addr ping_allowed[] = {
        { { { 192, 0, 2, 2 } } },
    };

    static NPF_ICMPV4_TYPE_MATCH(is_echo_request, NET_ICMPV4_ECHO_REQUEST);
    static NPF_IP_SRC_ADDR_ALLOWLIST(src_allowed, ping_allowed,
                                     ARRAY_SIZE(ping_allowed), NET_AF_INET);
    static NPF_ICMPV6_TYPE_MATCH(is_router_adv, NET_ICMPV6_RA);

    static NPF_RULE(accept_allowed_ping, NET_OK, is_echo_request, src_allowed);
    static NPF_RULE(drop_other_ping, NET_DROP, is_echo_request);
    static NPF_RULE(drop_router_adv, NET_DROP, is_router_adv);

    void install_my_filter(void) {
        npf_append_local_in_recv_rule(&accept_allowed_ping);
        npf_append_local_in_recv_rule(&drop_other_ping);
        npf_append_local_in_recv_rule(&drop_router_adv);
        npf_append_local_in_recv_rule(&npf_default_ok);
    }

A ``local_in`` rule list that ends with ``npf_default_drop`` has to accept the ICMP messages
the device depends on. This example accepts all ICMPv4 and ICMPv6 messages, which keeps IPv6
neighbor discovery, path MTU discovery and the pings to and from the device working:

.. code-block:: c

    static NPF_ICMPV4_MATCH(is_icmpv4);
    static NPF_ICMPV6_MATCH(is_icmpv6);

    static NPF_RULE(accept_icmpv4, NET_OK, is_icmpv4);
    static NPF_RULE(accept_icmpv6, NET_OK, is_icmpv6);

    void install_my_filter(void) {
        npf_append_local_in_recv_rule(&accept_icmpv4);
        npf_append_local_in_recv_rule(&accept_icmpv6);
        npf_append_local_in_recv_rule(&npf_default_drop);
    }

The IGMP condition matches the IGMP messages of any type. It is for the ``local_in`` rules as
well. A device that joins IPv4 multicast groups has to accept IGMP in a rule list that ends
with ``npf_default_drop``, or it does not answer the membership queries for its groups:

.. code-block:: c

    static NPF_IGMP_MATCH(is_igmp);

    static NPF_RULE(accept_igmp, NET_OK, is_igmp);

    void install_my_filter(void) {
        npf_append_local_in_recv_rule(&accept_igmp);
        npf_append_local_in_recv_rule(&npf_default_drop);
    }

The rate limit conditions match the packets that are within or over a limit, which is given as
a number of packets per unit of time and a burst. They do not look at the packet and can be
used in every rule list. A condition has a credit for as many packets as the burst is. Each
packet it is evaluated for takes one from the credit, which is given back at the rate of the
limit. A packet for which no credit is left is over the limit and takes nothing, so the
packets over the limit do not delay the next packet within the limit.

The credit is given back with the ticks of the system clock, and what a tick gives back beyond
the credit for the burst is lost. The burst therefore has to be at least the number of packets
that the rate allows per tick, or the build fails. With a burst of at least one packet more
than that, which for a rate of up to one packet per tick is a burst of 2 or more, the rate of
the limit is exact. Otherwise the time between two packets within the limit can be up to one
tick longer than the rate gives.

A rate limit condition has to be the last condition of its rule. The conditions of a rule are
evaluated in the given order up to the first one that is false, so that the rate limit then
only counts the packets that the other conditions of the rule match.

This example answers 10 ping requests per second, with a burst of up to 5 requests, and drops
the other ones, which keeps a flood of ping requests from taking up the device. The IPv4 and
the IPv6 rule use the same condition, so the limit is for the ping requests of both together:

.. code-block:: c

    static NPF_ICMPV4_TYPE_MATCH(is_echo_request, NET_ICMPV4_ECHO_REQUEST);
    static NPF_ICMPV6_TYPE_MATCH(is_echo_request_ipv6, NET_ICMPV6_ECHO_REQUEST);
    static NPF_RATE_LIMIT_OVER(over_ping_limit, 10, 1, 5);

    static NPF_RULE(drop_ping_flood, NET_DROP, is_echo_request, over_ping_limit);
    static NPF_RULE(drop_ping_flood_ipv6, NET_DROP, is_echo_request_ipv6, over_ping_limit);

    void install_my_filter(void) {
        npf_append_local_in_recv_rule(&drop_ping_flood);
        npf_append_local_in_recv_rule(&drop_ping_flood_ipv6);
        npf_append_local_in_recv_rule(&npf_default_ok);
    }

Rules that use the same condition must not match the same packet, as in this example, where
a packet is either an ICMPv4 or an ICMPv6 message. A packet is counted by each of these rules
that it gets to: the first rule above does not match a ping request within the limit, so the
evaluation goes on, and another rule with ``over_ping_limit`` that the request gets to would
count it once more and could find it over the limit.

The limit is for all packets that the rule matches and not for each sender, so one host that
sends more ping requests than the limit allows also takes the answers from the other hosts.
ICMPv6 should only be limited by message type as in this example: IPv6 neighbor discovery
uses ICMPv6 messages as well, and a device that drops them loses its connectivity.

:c:macro:`NPF_RATE_LIMIT` is the opposite condition and matches the packets that are within
the limit. This example accepts 20 ARP packets per second, with a burst of up to 10 packets,
drops the other ARP packets and accepts all other packets:

.. code-block:: c

    static NPF_ETH_TYPE_MATCH(is_arp, NET_ETH_PTYPE_ARP);
    static NPF_RATE_LIMIT(within_arp_limit, 20, 1, 10);

    static NPF_RULE(accept_arp_within_limit, NET_OK, is_arp, within_arp_limit);
    static NPF_RULE(drop_other_arp, NET_DROP, is_arp);

    void install_my_filter(void) {
        npf_append_recv_rule(&accept_arp_within_limit);
        npf_append_recv_rule(&drop_other_arp);
        npf_append_recv_rule(&npf_default_ok);
    }

A rate limit condition counts each packet it is evaluated for, and some packets are given to
a rule list more than once.

This is the case for the packets of a VLAN interface in ``npf_recv_rules`` and
``npf_send_rules``. A frame with a VLAN tag is given to ``npf_recv_rules`` for the Ethernet
interface it is received on and then for the VLAN interfaces on top of that interface, one
after the other up to the one of the frame. A packet that is sent on a VLAN interface is given
to ``npf_send_rules`` for the VLAN interface and then for the Ethernet interface below it. A
rate limit in these rule lists therefore counts such a packet two times or more, and lets
through a half of its rate or less, unless a :c:macro:`NPF_IFACE_MATCH` condition in front of
it selects one of these evaluations. In ``npf_recv_rules`` this has to be a condition for the
Ethernet interface, as the frames of a VLAN can be given to the rules for the interfaces of
other VLANs as well. In ``npf_send_rules`` it can be a condition for either of the two
interfaces.

This example limits the frames that are received on an Ethernet interface, with or without a
VLAN tag, to 100 per second, with a burst of up to 20 frames:

.. code-block:: c

    static NPF_IFACE_MATCH(from_eth, NULL);
    static NPF_RATE_LIMIT_OVER(over_limit, 100, 1, 20);

    static NPF_RULE(drop_flood, NET_DROP, from_eth, over_limit);

    void install_my_filter(void) {
        from_eth.iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));

        npf_append_recv_rule(&drop_flood);
        npf_append_recv_rule(&npf_default_ok);
    }

The same applies to the packets of an IP tunnel interface
(:kconfig:option:`CONFIG_NET_L2_IPIP`). A packet that is received from a tunnel is given to
``npf_recv_rules`` for the interface it is received on and then for the tunnel interface on
top of that interface, and a packet that is sent into a tunnel is given to ``npf_send_rules``
for the tunnel interface and then for the interface below it. A rate limit in these rule lists
needs an :c:macro:`NPF_IFACE_MATCH` condition in front of it as for a VLAN: for the interface
below the tunnel in ``npf_recv_rules``, and for either of the two interfaces in
``npf_send_rules``.

``npf_ipv4_recv_rules`` and ``npf_ipv6_recv_rules`` are evaluated for a packet from a tunnel
as it is received, on the interface below the tunnel, and then for the packet inside it, on
the tunnel interface. This is the same rule list two times if both are IPv4 or both are IPv6
packets. A rate limit in these rule lists counts both, unless an :c:macro:`NPF_IFACE_MATCH`
condition for one of the two interfaces is in front of it. ``npf_local_in_recv_rules`` is
evaluated once, for the packet inside on the tunnel interface.

A packet that the IP stack reassembles from fragments is given to the rule lists more than
once as well. ``npf_recv_rules`` is evaluated for each fragment, ``npf_ipv4_recv_rules`` or
``npf_ipv6_recv_rules`` for each fragment and then for the reassembled packet as well, and
``npf_local_in_recv_rules`` for the reassembled packet only. The conditions
:c:macro:`NPF_IP_REASSEMBLED_MATCH` and :c:macro:`NPF_IP_REASSEMBLED_UNMATCH` tell the
reassembled packet from the other ones.

The conditions :c:macro:`NPF_IP_FRAGMENT_MATCH` and :c:macro:`NPF_IP_FRAGMENT_UNMATCH` tell
the fragments from the other packets, which are the ones that were received in one piece and
the reassembled ones. A rule in ``npf_ipv4_recv_rules`` or ``npf_ipv6_recv_rules`` with
:c:macro:`NPF_IP_FRAGMENT_UNMATCH` therefore gets each packet once, whether it was fragmented
or not, as the rules in ``npf_local_in_recv_rules`` do. The conditions look at the headers of
the packet: at the more fragments flag and the fragment offset of an IPv4 packet, and for
the fragment header of an IPv6 packet, also behind other extension headers.

This example drops the fragments of IPv4 packets, for a device that only expects packets
which fit into one frame:

.. code-block:: c

    static NPF_IP_FRAGMENT_MATCH(is_fragment);

    static NPF_RULE(drop_fragments, NET_DROP, is_fragment);

    void install_my_filter(void) {
        npf_append_ipv4_recv_rule(&drop_fragments);
        npf_append_ipv4_recv_rule(&npf_default_ok);
    }

In ``npf_ipv4_recv_rules`` and ``npf_ipv6_recv_rules`` a rate limit condition therefore
counts a packet of two fragments three times, unless a condition in front of it selects what
is counted.

With :c:macro:`NPF_IP_FRAGMENT_UNMATCH` in front of it, the rate limit counts each packet
once, whether it was fragmented or not: the fragments are not counted, and the reassembled
packet is counted like a packet that was received in one piece. This example limits the IPv4
packets that are received to 100 per second, with a burst of up to 20 packets:

.. code-block:: c

    static NPF_IP_FRAGMENT_UNMATCH(not_fragment);
    static NPF_RATE_LIMIT_OVER(over_limit, 100, 1, 20);

    static NPF_RULE(drop_flood, NET_DROP, not_fragment, over_limit);

    void install_my_filter(void) {
        npf_append_ipv4_recv_rule(&drop_flood);
        npf_append_ipv4_recv_rule(&npf_default_ok);
    }

A rule list that accepts the packets within a limit with :c:macro:`NPF_RATE_LIMIT` and drops
the other ones has to accept the fragments with a rule in front of the one with the rate
limit, or they do not get to the reassembly:

.. code-block:: c

    static NPF_IP_FRAGMENT_MATCH(is_fragment);
    static NPF_RATE_LIMIT(within_limit, 100, 1, 20);

    static NPF_RULE(accept_fragments, NET_OK, is_fragment);
    static NPF_RULE(accept_within_limit, NET_OK, within_limit);

    void install_my_filter(void) {
        npf_append_ipv4_recv_rule(&accept_fragments);
        npf_append_ipv4_recv_rule(&accept_within_limit);
        npf_append_ipv4_recv_rule(&npf_default_drop);
    }

The fragments themselves are not limited in this way. With
:c:macro:`NPF_IP_REASSEMBLED_UNMATCH` in front of it instead, the rate limit counts the
packets as they are received: each fragment is counted like a packet, so that a fragmented
packet takes as much of the limit as it has fragments, and the packet that is reassembled
from them is accepted without being counted again:

.. code-block:: c

    static NPF_IP_REASSEMBLED_UNMATCH(not_reassembled);
    static NPF_RATE_LIMIT_OVER(over_limit, 100, 1, 20);

    static NPF_RULE(drop_flood, NET_DROP, not_reassembled, over_limit);

    void install_my_filter(void) {
        npf_append_ipv4_recv_rule(&drop_flood);
        npf_append_ipv4_recv_rule(&npf_default_ok);
    }

A rule list that counts the fragments and accepts the packets within a limit with
:c:macro:`NPF_RATE_LIMIT`, dropping the other ones, needs a rule that accepts the reassembled
packets with :c:macro:`NPF_IP_REASSEMBLED_MATCH` instead. This rule ends the evaluation of the
rule list for a reassembled packet, so the rules behind it are not applied to these packets. It
therefore goes directly in front of the rule with the rate limit, behind the rules that a
reassembled packet still has to pass. This example drops the IPv4 packets of more than 2000
bytes, accepts 100 of the other packets per second, with a burst of up to 20 packets, and drops
the rest. The rule for the reassembled packets is behind the one for the size, which only a
reassembled packet can match on a network with smaller frames, and in front of the one with the
rate limit, which has counted the fragments of the packet already:

.. code-block:: c

    static NPF_SIZE_MIN(more_than_2000_bytes, 2001);
    static NPF_IP_REASSEMBLED_MATCH(reassembled);
    static NPF_RATE_LIMIT(within_limit, 100, 1, 20);

    static NPF_RULE(drop_large, NET_DROP, more_than_2000_bytes);
    static NPF_RULE(accept_reassembled, NET_OK, reassembled);
    static NPF_RULE(accept_within_limit, NET_OK, within_limit);

    void install_my_filter(void) {
        npf_append_ipv4_recv_rule(&drop_large);
        npf_append_ipv4_recv_rule(&accept_reassembled);
        npf_append_ipv4_recv_rule(&accept_within_limit);
        npf_append_ipv4_recv_rule(&npf_default_drop);
    }

A rate limit in ``npf_recv_rules`` or in ``npf_local_in_recv_rules`` needs none of these
conditions. The first is evaluated for the packets as they are received and not for the
reassembled packet. The second is evaluated for each packet once, whether it was fragmented
or not, and a fragmented packet would not be limited at all there with
:c:macro:`NPF_IP_REASSEMBLED_UNMATCH` in front of the limit.

API Reference
*************

.. doxygengroup:: net_pkt_filter

.. doxygengroup:: npf_basic_cond

.. doxygengroup:: npf_eth_cond

.. doxygengroup:: npf_ip_cond

.. doxygengroup:: npf_udp_cond

.. doxygengroup:: npf_tcp_cond

.. doxygengroup:: npf_icmp_cond

.. doxygengroup:: npf_igmp_cond
