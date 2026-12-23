.. zephyr:code-sample:: net-pkt-filter
   :name: Network packet filter
   :relevant-api: net_pkt_filter

   Install network packet filter hooks.

Overview
********

This sample shows how to set network packet filters from a user application.

The source code for this sample application can be found at:
:zephyr_file:`samples/net/pkt_filter`.

Requirements
************

- :ref:`networking_with_host`

Building and Running
********************

A good way to run this sample application is with QEMU or native_sim board
as described in :ref:`networking_with_host`.

For demo purposes, the VLAN support needs to be enabled in host side like this.
Execute these commands in a terminal window:

.. code-block:: console

   $ cd tools/net-tools
   $ ./net-setup.sh  -c zeth-vlan.conf

Then follow these steps to build the network packet filter sample application for
either ``qemu_x86`` or ``native_sim`` boards:

.. zephyr-app-commands::
   :zephyr-app: samples/net/pkt_filter
   :board: <board to use>
   :conf: "prj.conf vlan.conf"
   :goals: build
   :compact:

In this example, we enable VLAN support with these settings:

The VLAN extra config file :zephyr_file:`samples/net/pkt_filter/vlan.conf`
creates two virtual LAN networks with these settings:

- VLAN tag 100: IPv4 198.51.100.1 and IPv6 2001:db8:100::1
- VLAN tag 200: IPv4 203.0.113.1 and IPv6 2001:db8:200::1

In network shell, you can monitor the network packet filters:

.. code-block:: console

   uart:~$ net filter
   Rule  Type        Verdict   Pkt-Prio  Queue  Thread-Prio  Tests
   [ 1]  recv        OK             N/A    N/A          N/A  3    iface[2],eth vlan type[0x0800],size max[200]
   [ 2]  recv        OK             N/A    N/A          N/A  3    iface[3],eth vlan type[0x0800],size min[100]
   [ 3]  recv        OK             N/A    N/A          N/A  1    iface[1]
   [ 4]  recv        OK             N/A    N/A          N/A  2    iface[2],eth vlan type[0x0806]
   [ 5]  recv        OK             N/A    N/A          N/A  2    iface[3],eth vlan type[0x0806]
   [ 6]  recv        OK             N/A    N/A          N/A  2    iface[3],eth vlan type[0x86dd]
   [ 7]  recv        DROP           N/A    N/A          N/A  0
   [ 8]  local recv  OK             N/A    N/A          N/A  1    local_in[fn=0x804a755, data=0x809204c]
   [ 9]  local recv  DROP           N/A    N/A          N/A  2    iface[3],udp dst port[4242]
   [10]  local recv  DROP           N/A    N/A          N/A  2    tcp flags[0x02/0x12],tcp dst port[8080]
   [11]  local recv  DROP           N/A    N/A          N/A  3    udp dst port[5000],ip src block[203.0.113.2],ip src block[2001:db8:200::2]
   [12]  local recv  DROP           N/A    N/A          N/A  2    iface[3],icmpv4 type[8]
   [13]  local recv  DROP           N/A    N/A          N/A  2    iface[1],icmpv6 type[134]
   [14]  local recv  DROP           N/A    N/A          N/A  2    icmpv4 type[8],rate over[2/1s burst 5]
   [15]  local recv  DROP           N/A    N/A          N/A  2    icmpv6 type[128],rate over[2/1s burst 5]
   [16]  local recv  OK             N/A    N/A          N/A  0
   [17]  IPv4 recv   DROP           N/A    N/A          N/A  2    iface[3],ip fragment
   [18]  IPv4 recv   OK             N/A    N/A          N/A  1    ip src block[192.0.2.2,198.51.100.3]
   [19]  IPv6 recv   OK             N/A    N/A          N/A  1    ip src block[2001:db8::2,2001:db8::100:2]

The above sample application network packet filter rules can be interpreted
like this:

* Rule 1: Allow IPv4 (Ethernet type 0x0800) packets with max size 200 bytes
  to network interface 2 which is the first VLAN interface.

* Rule 2: Allow IPv4 packets with min size 100 bytes to network interface 3
  which is the second VLAN interface.

* Rule 3: Allow all incoming traffic to Ethernet interface 1

* Rule 4: Allow ARP packets (Ethernet type 0x0806) to VLAN interface 2

* Rule 5: Allow ARP packets (Ethernet type 0x0806) to VLAN interface 3

* Rule 6: Allow IPv6 packets (Ethernet type 0x86dd) to VLAN interface 3

* Rule 7: Drop all other packets. This also means that IPv6 packets to VLAN
  interface 2 are dropped.

* Rule 8: Call the ``handler_local_in()`` function of the sample for each received UDP, TCP or
  ICMP packet. The function counts the packets and returns false, so this rule does not match
  any packet and the rules that follow decide what happens to it.

* Rule 9: Drop UDP datagrams to port 4242 received from network interface 3, which is the
  second VLAN interface.

* Rule 10: Drop TCP connection requests to port 8080. A connection request is a TCP segment
  with the SYN flag (0x02) set and the ACK flag (0x10) clear.

* Rule 11: Accept UDP datagrams to port 5000 from one host only, the peer on the second VLAN,
  by dropping the ones that are not from ``203.0.113.2`` or ``2001:db8:200::2``. Each address
  condition only restricts the packets of its address family and is true for the packets of
  the other one, so one rule can have a condition for the IPv4 and one for the IPv6 address.

* Rule 12: Drop ICMPv4 echo requests (ICMPv4 type 8) received from network interface 3, so
  that the second VLAN interface does not answer ping requests.

* Rule 13: Drop ICMPv6 router advertisements (ICMPv6 type 134) received from Ethernet
  interface 1, so that a router on that network cannot configure the interface. A router on
  the second VLAN still can, as the rule does not match the packets of that interface.

* Rule 14: Drop the ICMPv4 echo requests that are over a limit of 2 packets per second, which
  a burst of up to 5 packets can exceed, so that only a limited rate of ping requests is
  answered. The echo requests received from network interface 3 are not counted, as rule 12
  has dropped them before.

* Rule 15: Drop the ICMPv6 echo requests (ICMPv6 type 128) that are over a limit of the same
  rate and burst. The two rules have a rate limit condition each, so the IPv4 and the IPv6
  ping requests are limited independently of each other.

* Rule 16: Accept all other packets.

* Rule 17: Drop the fragments of IPv4 packets received from network interface 3, so that the
  second VLAN interface does not accept fragmented IPv4 packets. The IPv4 rules are evaluated
  for each fragment before the packet is reassembled.

* Rule 18: Drop IPv4 packets where the source address is either ``192.0.2.2`` or
  ``198.51.100.3``.

* Rule 19: Drop IPv6 packets where the source address is either ``2001:db8::2`` or
  ``2001:db8::100:2``.

The extra config file :zephyr_file:`samples/net/pkt_filter/priority.conf` enables the network
packet priority option :kconfig:option:`CONFIG_NET_SAMPLE_USE_PACKET_PRIORITIES`, with which
the sample installs extra rules for setting up the priorities. It also creates two receive
traffic class queues (:kconfig:option:`CONFIG_NET_TC_RX_COUNT`) and lets high priority packets
skip them (:kconfig:option:`CONFIG_NET_TC_RX_SKIP_FOR_HIGH_PRIO`), which the ``Queue`` and
``Thread-Prio`` columns below show:

.. zephyr-app-commands::
   :zephyr-app: samples/net/pkt_filter
   :board: <board to use>
   :conf: "prj.conf vlan.conf"
   :gen-args: -DEXTRA_CONF_FILE=priority.conf
   :goals: build
   :compact:

.. code-block:: console

   uart:~$ net filter
   Rule  Type        Verdict   Pkt-Prio  Queue  Thread-Prio  Tests
   [ 1]  recv        CONTINUE         1      0            1  1    iface[1]
   [ 2]  recv        CONTINUE         7      2         SKIP  2    iface[1],eth type[0x88f7]
   [ 3]  recv        CONTINUE         2      0            1  2    iface[1],eth type[0x8100]
   [ 4]  recv        CONTINUE         1      0            1  2    iface[2],eth vlan type[0x0806]
   [ 5]  recv        CONTINUE         1      0            1  2    iface[3],eth vlan type[0x0806]
   [ 6]  recv        OK             N/A    N/A          N/A  3    iface[2],eth vlan type[0x0800],size max[200]
   [ 7]  recv        OK             N/A    N/A          N/A  3    iface[3],eth vlan type[0x0800],size min[100]
   [ 8]  recv        OK             N/A    N/A          N/A  1    iface[1]
   [ 9]  recv        OK             N/A    N/A          N/A  2    iface[2],eth vlan type[0x0806]
   [10]  recv        OK             N/A    N/A          N/A  2    iface[3],eth vlan type[0x0806]
   [11]  recv        OK             N/A    N/A          N/A  2    iface[3],eth vlan type[0x86dd]
   [12]  recv        DROP           N/A    N/A          N/A  0
   [13]  local recv  OK             N/A    N/A          N/A  1    local_in[fn=0x804a755, data=0x809324c]
   [14]  local recv  DROP           N/A    N/A          N/A  2    iface[3],udp dst port[4242]
   [15]  local recv  DROP           N/A    N/A          N/A  2    tcp flags[0x02/0x12],tcp dst port[8080]
   [16]  local recv  DROP           N/A    N/A          N/A  3    udp dst port[5000],ip src block[203.0.113.2],ip src block[2001:db8:200::2]
   [17]  local recv  DROP           N/A    N/A          N/A  2    iface[3],icmpv4 type[8]
   [18]  local recv  DROP           N/A    N/A          N/A  2    iface[1],icmpv6 type[134]
   [19]  local recv  DROP           N/A    N/A          N/A  2    icmpv4 type[8],rate over[2/1s burst 5]
   [20]  local recv  DROP           N/A    N/A          N/A  2    icmpv6 type[128],rate over[2/1s burst 5]
   [21]  local recv  OK             N/A    N/A          N/A  0
   [22]  IPv4 recv   DROP           N/A    N/A          N/A  2    iface[3],ip fragment
   [23]  IPv4 recv   OK             N/A    N/A          N/A  1    ip src block[192.0.2.2,198.51.100.3]
   [24]  IPv6 recv   OK             N/A    N/A          N/A  1    ip src block[2001:db8::2,2001:db8::100:2]

The above sample application network packet filter rules can be interpreted
like this:

* Rules 1 - 5: Add rules to set network packet priority to certain type packets.

* Rules 6 - 24: These are the same as in previous rule list.

The network statistics can be used to see that the packets are dropped.
Use ``net stats`` command to monitor statistics.

You can verify the rules from network shell:

.. code-block:: console

   uart:~$ net ping 2001:db8:100::2 -c 2
   PING 2001:db8:100::2
   Ping timeout
   --- ping statistics ---
   2 packets transmitted, 0 received, 100% packet loss
   uart:~$ net stats 2
   Interface 0x8089c6c (Virtual) [2]
   ==================================
   IPv6 recv      0        sent    13      drop    0       forwarded       0
   IPv6 ND recv   0        sent    7       drop    0
   IPv6 MLD recv  0        sent    6       drop    1
   ...
   ICMP recv      0        sent    15      drop    1
   ...
   Filter drop rx 10       IPv4    0       IPv6    0       local   0       tx      0
   Bytes received 0
   Bytes sent     904
   Processing err 10

   uart:~$ net ping 198.51.100.2 -c 1
   PING 198.51.100.2
   28 bytes from 198.51.100.2 to 198.51.100.1: icmp_seq=1 ttl=64 time=70 ms
   --- ping statistics ---
   1 packets transmitted, 1 received, 0% packet loss
   rtt min/avg/max = 70/70/70 ms

   uart:~$ net ping 198.51.100.2 -c 1 -s 201
   PING 198.51.100.2
   Ping timeout
   --- ping statistics ---
   1 packets transmitted, 0 received, 100% packet loss

   uart:~$ net ping 203.0.113.2 -c 1
   PING 203.0.113.2
   Ping timeout
   --- ping statistics ---
   1 packets transmitted, 0 received, 100% packet loss

   uart:~$ net ping 203.0.113.2 -c 1 -s 101
   PING 203.0.113.2
   125 bytes from 203.0.113.2 to 203.0.113.1: icmp_seq=1 ttl=64 time=10 ms
   --- ping statistics ---
   1 packets transmitted, 1 received, 0% packet loss
   rtt min/avg/max = 10/10/10 ms

The UDP and TCP rules can be verified from the host, for example with ``nc``. A UDP datagram
that the host sends to port 4242 of ``203.0.113.1`` is dropped without an answer, while one to
another port is answered with an ICMP port unreachable message, as no application listens to
it. A tool like ``tcpdump`` on the ``vlan.200`` interface of the host shows the answer. The
datagram needs at least 54 bytes of data to get past rule 2:

.. code-block:: console

   $ head -c 64 /dev/zero | nc -u -w1 203.0.113.1 4242
   $ head -c 64 /dev/zero | nc -u -w1 203.0.113.1 4243

A datagram to port 5000 of that address is answered as well, because the host sends it from
``203.0.113.2``, but one to port 5000 of ``198.51.100.1`` is not, because the host sends it
from ``198.51.100.2``:

.. code-block:: console

   $ head -c 64 /dev/zero | nc -u -w1 203.0.113.1 5000
   $ head -c 64 /dev/zero | nc -u -w1 198.51.100.1 5000

In the same way, a TCP connection request to port 8080 of ``198.51.100.1`` is not answered, so
the first of these commands reports a timeout, while one to another port is answered with a
reset, so the second one reports that the connection is refused:

.. code-block:: console

   $ nc -zv -w3 198.51.100.1 8080
   $ nc -zv -w3 198.51.100.1 8081

The dropped packets are counted in the local filter statistics of the interface they are
received from:

.. code-block:: console

   uart:~$ net stats 3
   Interface 0x8091ec8 (Virtual) [3]
   ==================================
   ...
   Filter drop rx 1        IPv4    0       IPv6    0       local   1       tx      0

The ``Filter drop rx`` counter holds the answer to the ``net ping 203.0.113.2 -c 1`` command
above, which rule 2 drops as it is smaller than 100 bytes.

Rule 12 only drops the echo requests that are received. The last ``net ping`` command
above still gets its answer because echo replies are not filtered, but a
``ping -s 100 203.0.113.1`` from the host is not answered. The dropped echo requests are
counted in the same statistics.

The rate limit of the ping requests can be seen with a ping from the host that sends more
than two requests per second, for example five per second to the first VLAN interface:

.. code-block:: console

   $ ping -i 0.2 -c 25 198.51.100.1

About 14 of the 25 requests are answered: the first ones without a gap, as the burst allows,
and then two per second. The other ones are dropped and counted in the local filter
statistics of the interface. A ping with the default interval of one second is not limited.
The same applies to a ``ping -i 0.2 -c 25 2001:db8:200::1`` to the second VLAN interface. As
IPv4 and IPv6 have a limit each, the two commands get as many answers when they run at the
same time.

The sample reassembles the packets that are received in fragments, as
:kconfig:option:`CONFIG_NET_IPV4_FRAGMENT` and :kconfig:option:`CONFIG_NET_IPV6_FRAGMENT` are
enabled. A ping request that is too large for one frame shows this, for example one with 2000
bytes of data, which the host sends in two fragments:

.. code-block:: console

   $ ping -s 2000 -i 0.2 -c 25 2001:db8:200::1

The requests are answered, in fragments as well. The local-in rules are evaluated for the
reassembled packet and not for its fragments, so the rate limit counts each of these requests
once, and about 14 of the 25 are answered here too. A request of more than two fragments, for
example one with ``-s 3000``, is not answered, as the sample keeps the default of 2 for
:kconfig:option:`CONFIG_NET_IPV6_FRAGMENT_MAX_PKT`.

The command pings the IPv6 address of the second VLAN interface because the other rules keep
a large ping request of the host from the other addresses of the sample: rule 1 only accepts
IPv4 packets of up to 200 bytes from the first VLAN interface, rule 7 drops the IPv6 packets
from it, rules 12 and 17 drop the IPv4 ping requests and the IPv4 fragments from the second
VLAN interface, and rules 18 and 19 drop the packets that the host sends from its addresses
on the Ethernet interface.

Rule 17 can be seen with a UDP datagram that is too large for one frame. The host sends the
2000 bytes of this one in two fragments, which the rule drops, so the datagram is not
answered with an ICMP port unreachable message like the one of 64 bytes above:

.. code-block:: console

   $ head -c 2000 /dev/zero | nc -u -w1 203.0.113.1 4243

The two fragments are counted in the IPv4 filter statistics of the interface:

.. code-block:: console

   uart:~$ net stats 3
   Interface 0x80980d4 (Virtual) [3]
   ==================================
   ...
   Filter drop rx 0        IPv4    2       IPv6    0       local   0       tx      0

Rule 13 can be checked with a router on the host that advertises a prefix on the
Ethernet interface and on the second VLAN, for example ``radvd`` with this configuration:

.. code-block:: none

   interface zeth
   {
           AdvSendAdvert on;
           MaxRtrAdvInterval 10;
           prefix 2001:db8::/64
           {
           };
   };

   interface vlan.200
   {
           AdvSendAdvert on;
           MaxRtrAdvInterval 10;
           prefix 2001:db8:200::/64
           {
           };
   };

.. code-block:: console

   $ sudo radvd -n -m stderr -C radvd.conf

The sample drops the router advertisements that it receives from the Ethernet interface, so
that interface keeps the addresses it has. The second VLAN interface configures an address from
the prefix that is advertised there:

.. code-block:: console

   uart:~$ net ipv6
   ...
   IPv6 addresses for interface 1 (0x8092d50) (Ethernet)
   ====================================================
   Unicast:

   Type            State           Lifetime (sec)  Ref     Address
   autoconf        preferred             infinite  1       fe80::5eff:fe00:533b/128
   manual          preferred             infinite  1       2001:db8::1/128
   ...
   IPv6 addresses for interface 3 (0x8092fa8) (Virtual)
   ===================================================
   Unicast:

   Type            State           Lifetime (sec)  Ref     Address
   manual          preferred             infinite  1       2001:db8:200::1/64
   autoconf        preferred             infinite  1       fe80::5eff:fe00:533b/128
   autoconf        preferred                86400  1       2001:db8:200::5eff:fe00:533b/64
   ...

The dropped router advertisements are counted in the local filter statistics of the Ethernet
interface, which ``net stats 1`` shows.
