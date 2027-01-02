::area:: Networking
::pr:: 119558

::release-notes::
The DHCPv4 client now takes the leased address, the lease's DNS servers and
the gateway it installed off the interface on every path that gives a lease
up, and waits about ten seconds before restarting after a refused request
or a declined address.

::migration-guide::
The DHCPv4 client now raises ``NET_EVENT_IPV4_DHCP_STOP`` before it gives the
lease up, where it used to raise it last. An application that stops the client
and inspects the interface from that handler now sees the leased address and
the lease's DNS servers still installed; they are taken away after it returns,
the address last. Move such work to the handler for
``NET_EVENT_IPV4_ADDR_DEL``, which is now the final event of a teardown.
