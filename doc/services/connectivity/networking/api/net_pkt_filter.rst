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

A packet that the IP stack reassembles from fragments is given to the rule lists more than
once. ``npf_recv_rules`` is evaluated for each fragment, ``npf_ipv4_recv_rules`` or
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
