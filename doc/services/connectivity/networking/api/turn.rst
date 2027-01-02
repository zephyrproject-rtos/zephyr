.. _turn_interface:

TURN
####

.. contents::
    :local:
    :depth: 2

Overview
********

Traversal Using Relays around NAT (TURN, :rfc:`8656`) gives a device behind a
NAT an address on a server in the public network, the relayed transport
address: what peers send to that address, the server passes on to the device.
A device asks for the address with an Allocate request, keeps it with Refresh
requests and gives it back with a Refresh request for a lifetime of 0. TURN
uses the messages of :ref:`STUN <stun_interface>`, and a server asks its clients
for the long-term credentials of :rfc:`8489` section 9.2, a user name and a
password.

The TURN client makes, refreshes and deletes an allocation over UDP, answers
the server's request for credentials, installs the permissions of peers and
exchanges data with them, in Send and Data indications or over channels. What
is not part of it is listed in :ref:`turn_limitations`.

The client does no I/O and has no clock, as the Binding transaction of the STUN
library: the application sends what it is told to send, feeds in what it
receives and says what time it is. It is built on the message codec and the
retransmission timer of the STUN library.

.. note::

   This library is marked :ref:`experimental <api_lifecycle_experimental>`. The
   API and the Kconfig options may change between releases.

Configuration
*************

Enable the client with :kconfig:option:`CONFIG_TURN`, which needs
:kconfig:option:`CONFIG_STUN`. A minimal ``prj.conf`` is:

.. code-block:: kconfig

   CONFIG_NETWORKING=y
   CONFIG_STUN=y
   CONFIG_TURN=y

Password algorithms
   A server that names no password algorithm takes the MD5 key of the
   credentials, so the client enables :kconfig:option:`CONFIG_PSA_WANT_ALG_MD5`
   by default. Without that option the client works only with servers that
   offer the SHA-256 password algorithm, which takes
   :kconfig:option:`CONFIG_PSA_WANT_ALG_SHA_256`.

Sizes
   :kconfig:option:`CONFIG_TURN_USERNAME_MAX_LEN`,
   :kconfig:option:`CONFIG_TURN_REALM_MAX_LEN` and
   :kconfig:option:`CONFIG_TURN_NONCE_MAX_LEN`, 128 bytes each by default. An
   allocation keeps the user name, the realm and the nonce, and the request it
   builds has room for all three, so the options set the size of
   :c:struct:`turn_allocation`. An allocation on a server with a longer realm or
   nonce fails.

Permissions
   :kconfig:option:`CONFIG_TURN_MAX_PERMISSIONS`, 4 by default: the IP addresses
   of peers an allocation holds permissions for at a time. The option sets the
   size of :c:struct:`turn_allocation` as well.

Channels
   :kconfig:option:`CONFIG_TURN_MAX_CHANNELS`, 4 by default: the peers an
   allocation holds channel bindings for at a time. The option sets the size of
   :c:struct:`turn_allocation` as well.

Address families
   :kconfig:option:`CONFIG_NET_IPV4` and :kconfig:option:`CONFIG_NET_IPV6`, for
   the address of the server, the relayed address and the addresses of the
   peers.

Retransmission schedule
   The requests are retransmitted on the schedule of the STUN library:
   :kconfig:option:`CONFIG_STUN_RTO_MS`,
   :kconfig:option:`CONFIG_STUN_MAX_TRANSMITS` and
   :kconfig:option:`CONFIG_STUN_FINAL_WAIT_RTO`.

Logging
   :kconfig:option:`CONFIG_TURN_LOG_LEVEL_DBG` and its siblings, available
   under :kconfig:option:`CONFIG_NET_LOG`.

Usage
*****

Making an allocation
====================

An allocation is a :c:struct:`turn_allocation` of the application. Each of
:c:func:`turn_allocate_start`, :c:func:`turn_allocation_authenticate`,
:c:func:`turn_refresh_start` and :c:func:`turn_create_permission_start` starts
a transaction and gives the request to send;
:c:func:`turn_allocation_next_step` then says what to do next, and
:c:func:`turn_allocation_on_datagram` takes what the socket received. In the
example ``send_datagram()`` and ``receive_datagram()`` stand for the socket of
the application, ``username`` and ``password`` for its credentials:

.. code-block:: c

   #include <zephyr/kernel.h>
   #include <zephyr/net/turn.h>
   #include <zephyr/random/random.h>

   static struct turn_allocation alloc;

   /* Carry the transaction that was started to its end. */
   static void run(struct stun_txn_step *step)
   {
           static uint8_t buf[1280];
           struct net_sockaddr_storage from;
           uint8_t txid[STUN_TXID_SIZE];
           int len;

           for (;;) {
                   switch (step->action) {
                   case STUN_TXN_SEND:
                           send_datagram(step->tx, step->tx_len);
                           break;
                   case STUN_TXN_WAIT:
                           /* A datagram, or 0 when that time has come. */
                           len = receive_datagram(&from, buf, sizeof(buf), step->wait_until_ms);
                           if (len > 0) {
                                   (void)turn_allocation_on_datagram(&alloc, net_sad(&from), buf,
                                                                     (size_t)len);
                           }
                           break;
                   default:
                           /* STUN_TXN_DONE or STUN_TXN_FAILED: see alloc.state and alloc.fail */
                           return;
                   }

                   if (alloc.state == TURN_ALLOCATION_CHALLENGED) {
                           /* The server asks for credentials, or has a new nonce. */
                           if (sys_csrand_get(txid, sizeof(txid)) != 0 ||
                               turn_allocation_authenticate(&alloc, username, password, txid,
                                                            k_uptime_get_32(), step) != 0) {
                                   return;
                           }
                   } else if (turn_allocation_next_step(&alloc, k_uptime_get_32(), step) != 0) {
                           return;
                   }
           }
   }

   int allocate(const struct net_sockaddr *server)
   {
           uint8_t txid[STUN_TXID_SIZE];
           struct stun_txn_step step;

           if (sys_csrand_get(txid, sizeof(txid)) != 0 ||
               turn_allocate_start(&alloc, server, txid, "my-app", k_uptime_get_32(), &step) != 0) {
                   return -EIO;
           }
           run(&step);
           /* alloc.relayed is the relayed address, kept for alloc.lifetime_s seconds */
           return (alloc.state == TURN_ALLOCATION_ALLOCATED) ? 0 : -EIO;
   }

   /* Keep the allocation for lifetime_s more seconds, or delete it with 0. */
   int refresh(uint32_t lifetime_s)
   {
           uint8_t txid[STUN_TXID_SIZE];
           struct stun_txn_step step;

           if (sys_csrand_get(txid, sizeof(txid)) != 0 ||
               turn_refresh_start(&alloc, lifetime_s, txid, k_uptime_get_32(), &step) != 0) {
                   return -EIO;
           }
           run(&step);
           if (lifetime_s == 0U) {
                   return (alloc.state == TURN_ALLOCATION_RELEASED) ? 0 : -EIO;
           }
           return (alloc.state == TURN_ALLOCATION_ALLOCATED) ? 0 : -EIO;
   }

The first request of an allocation carries no credentials
(:rfc:`8489` section 9.2.3.1). A server that wants them answers with a 401
error, its realm and a nonce, and the allocation is in
:c:enumerator:`TURN_ALLOCATION_CHALLENGED` until
:c:func:`turn_allocation_authenticate` sends the request again, signed. A
server that wants none answers the first request with the allocation.

An allocation made without a 401 error is not authenticated: the response to
the first request carries no integrity check, so whoever sees the request can
answer it in place of the server. An application that has credentials for its
server takes an allocation that came without a challenge as a failure.

In :c:enumerator:`TURN_ALLOCATION_ALLOCATED` the ``relayed`` member is the
relayed transport address, ``mapped`` the address the server sees the device
at, as a Binding request would tell it, ``lifetime_s`` the time the server
keeps the allocation for and ``expires_ms`` the time on the clock of the
application that it runs out. A server may leave the second address out; the
member is then zeroed.

A datagram is the response only if it comes from the server and carries the
transaction id of the request in flight. For any other one
:c:func:`turn_allocation_on_datagram` returns an error and changes nothing, so
on a socket that carries other traffic every datagram can be offered to it:
``-ENOENT``, or ``-EALREADY`` while no transaction is in flight, tells that the
datagram belongs to somebody else. An application that exchanges data with
peers offers each datagram to :c:func:`turn_data_parse` before that, see
:ref:`turn_relayed_data`.

Credentials
===========

:c:func:`turn_allocation_authenticate` computes the key of the credentials for
the realm of the server and keeps the key, not the password. The password
algorithm is SHA-256 if the server's PASSWORD-ALGORITHMS lists SHA-256 and MD5
and the build has both (:rfc:`8656` section 6), else the first one of the list
that the build has, or MD5 if the server sends no such list. The requests are
signed with
MESSAGE-INTEGRITY-SHA256 for a server that sends the list and with
MESSAGE-INTEGRITY for one that does not, and they carry USERHASH instead of
USERNAME if the nonce of the server announces user name anonymity
(:rfc:`8489` section 9.2).

A server replaces its nonce from time to time and answers a request
that carries the old one with a 438 error; the allocation is then in
:c:enumerator:`TURN_ALLOCATION_CHALLENGED` again, during a Refresh or a
CreatePermission transaction as well, and
:c:func:`turn_allocation_authenticate` sends the request once more with the
new nonce. The allocation has its key by then, so the function
takes ``NULL`` for the user name and the password and signs with that key: the
application does not have to keep the password after the first call. After the
fourth 438 error in a row the transaction fails. A 438 error changes the nonce
only: one with another realm, another password algorithm or another user name
anonymity than the 401 error had is dropped as a response that failed the
integrity check is.

The user name and the password have to be processed with the OpaqueString
profile (:rfc:`8265`) before they are given to the client. Printable ASCII
needs no processing.

A response to a signed request is taken only if it passes the integrity check
with the key. One that does not is dropped and the transaction goes on; if no
other response comes, the transaction fails with
:c:enumerator:`TURN_ALLOCATION_FAIL_INTEGRITY` at the end of the retransmission
schedule.

Keeping and deleting the allocation
===================================

The server deletes an allocation when its lifetime runs out, 10 minutes after
the last Allocate or Refresh transaction unless the server sets another time
(:rfc:`8656` section 6). The client has no timer for it: the application calls
:c:func:`turn_refresh_start` before its clock reaches ``expires_ms``,
:rfc:`8656` section 8 suggests a minute before that. The lifetime in the request
is a wish; the one the server grants is in ``lifetime_s`` after the transaction,
and ``expires_ms`` is that long after the start of the transaction.

A lifetime of 0 deletes the allocation and brings it to
:c:enumerator:`TURN_ALLOCATION_RELEASED`. An application that needs the
allocation no longer deletes it this way: the library keeps nothing of an
allocation outside its :c:struct:`turn_allocation`, so a structure that is
zeroed or started again with :c:func:`turn_allocate_start` forgets an
allocation that the server goes on keeping until its lifetime runs out.

After a Refresh transaction that failed :c:func:`turn_refresh_start` may be
called again, unless the server answered with the 437 (Allocation Mismatch)
error: it has the allocation no longer.

A Refresh transaction that failed with
:c:enumerator:`TURN_ALLOCATION_FAIL_UNAUTHENTICATED` is the other exception. The
server did not accept the password given to
:c:func:`turn_allocation_authenticate` after a 438 error, or the password of
the user has changed on the server. The key of an allocation cannot be replaced:
another :c:func:`turn_refresh_start`, with a lifetime of 0 as well, is signed
with the key the server refused. The application gives the allocation up and
the server deletes it when its lifetime runs out. Until then the server answers
an Allocate request from the same socket with the 437 error (:rfc:`8656` section
7.2), so a new allocation is made from another socket.

.. _turn_relayed_data:

Exchanging data with a peer
===========================

The server relays data between the allocation and a peer only while the
allocation has a permission for the IP address of that peer (:rfc:`8656`
section 9). :c:func:`turn_create_permission_start` starts the CreatePermission
transaction that installs the permission of one peer; the transaction is
carried to its end as the others are. A permission is for the IP address,
whatever the port. The peer is of the address family of the relayed address, so
an allocation with an IPv4 relayed address has IPv4 peers only. The function
returns ``-EPERM`` unless the allocation is in
:c:enumerator:`TURN_ALLOCATION_ALLOCATED`: after a Refresh transaction that
failed, a Refresh transaction has to succeed first.

A permission lasts 300 seconds, counted from the start of its transaction, and
the same call for the same IP address renews it. The client has no timer for
it: the application renews the permissions it needs before they run out. The
``permissions`` member of the allocation has them, each with the time it runs
out. An allocation holds :kconfig:option:`CONFIG_TURN_MAX_PERMISSIONS` of them:
while that many are in force, :c:func:`turn_create_permission_start` returns
``-ENOSPC`` for one more IP address. The permissions end with the allocation.
That is when it is deleted and when its ``expires_ms`` has passed.

:c:func:`turn_send_build` writes a Send indication, which asks the server to
send data from the relayed address to a peer, and :c:func:`turn_data_parse`
reads a Data indication, in which the server passes on what a peer sent to the
relayed address. Both return ``-EPERM`` for a peer without a permission in
force. In the example ``on_peer_data()`` stands for what the application does
with the data, and ``run()`` of the example above calls ``on_datagram()`` in
place of :c:func:`turn_allocation_on_datagram`:

.. code-block:: c

   /* Let the peer exchange data with the allocation for 300 seconds. */
   int permit(const struct net_sockaddr *peer)
   {
           uint8_t txid[STUN_TXID_SIZE];
           struct stun_txn_step step;

           if (sys_csrand_get(txid, sizeof(txid)) != 0 ||
               turn_create_permission_start(&alloc, peer, txid, k_uptime_get_32(), &step) != 0) {
                   return -EIO;
           }
           run(&step);
           return (alloc.state == TURN_ALLOCATION_ALLOCATED &&
                   alloc.fail == TURN_ALLOCATION_FAIL_NONE) ? 0 : -EIO;
   }

   int send_to_peer(const struct net_sockaddr *peer, const uint8_t *data, size_t data_len)
   {
           static uint8_t buf[1280];
           uint8_t txid[STUN_TXID_SIZE];
           int len;

           if (sys_csrand_get(txid, sizeof(txid)) != 0) {
                   return -EIO;
           }
           len = turn_send_build(&alloc, peer, data, data_len, txid, k_uptime_get_32(), buf,
                                 sizeof(buf));
           if (len < 0) {
                   return len;
           }
           send_datagram(buf, (size_t)len);
           return 0;
   }

   /* A datagram of the server: the data of a peer, or the response to the request in flight. */
   void on_datagram(const struct net_sockaddr *from, const uint8_t *buf, size_t len)
   {
           struct net_sockaddr_storage peer;
           const uint8_t *data;
           size_t data_len;
           int rc;

           rc = turn_data_parse(&alloc, from, buf, len, k_uptime_get_32(), &peer, &data,
                                &data_len);
           if (rc == 0) {
                   on_peer_data(net_sad(&peer), data, data_len);
           } else if (rc == -ENOENT) {
                   (void)turn_allocation_on_datagram(&alloc, from, buf, len);
           }
   }

:c:func:`turn_data_parse` returns ``-ENOENT`` for a datagram that is not a Data
indication, and :c:func:`turn_allocation_on_datagram` takes that one. Any other
error is a Data indication to drop. The data the function gives is inside the
datagram. Data of a peer comes at any time, so the application gives
``on_datagram()`` what the socket receives between the transactions as well.

An indication is not answered and not sent again, and it carries no
credentials. A Send indication takes a new random transaction id and can be
built while a transaction is in flight. Its buffer takes the data, padded to
a multiple of 4 bytes, and 44 bytes more for an IPv4 peer or 56 for an IPv6
one.

A Data indication has no integrity check (:rfc:`8656` section 21.1.4). The
client takes one from the address of the server only, and whoever can send a
datagram with that address can pass data for that of a peer: the protocol that
runs over the relay protects itself.

.. _turn_channels:

Channels
========

A channel carries the data of one peer in ChannelData messages, which add 4
bytes to the data where a Send indication adds 44 or more (:rfc:`8656`
section 12).
:c:func:`turn_channel_bind_start` starts the ChannelBind transaction that binds
a channel to the address and port of a peer. The client takes the number of the
channel: entry ``i`` of the ``channels`` member of the allocation is the channel
``TURN_CHANNEL_NUMBER_MIN + i``, and the application names the peer only. The
transaction installs or refreshes the permission of the peer as well, and ends
as a CreatePermission transaction does.

A binding lasts 600 seconds, counted from the start of its transaction, and the
same call for the same peer renews it. Its permission lasts 300 seconds as any
other, so a peer that is to be heard is bound, or permitted, again within that
time. The bindings end with the allocation, as the permissions do.

:c:func:`turn_channel_data_build` writes a ChannelData message for a peer with
a binding in force, and :c:func:`turn_channel_data_parse` reads one of the
server. Once a channel is bound, the server sends the data of that peer in
ChannelData messages; the application may still send to it with
:c:func:`turn_send_build`. Both functions return ``-EPERM`` unless the binding
and the permission of the peer are in force. This ``on_datagram()`` takes the
place of the one above:

.. code-block:: c

   int send_on_channel(const struct net_sockaddr *peer, const uint8_t *data, size_t data_len)
   {
           static uint8_t buf[TURN_CHANNEL_DATA_HEADER_SIZE + 1200];
           int len;

           len = turn_channel_data_build(&alloc, peer, data, data_len, k_uptime_get_32(), buf,
                                         sizeof(buf));
           if (len < 0) {
                   return len;
           }
           send_datagram(buf, (size_t)len);
           return 0;
   }

   /* A datagram of the server: data on a channel, data in an indication, or a response. */
   void on_datagram(const struct net_sockaddr *from, const uint8_t *buf, size_t len)
   {
           struct net_sockaddr_storage peer;
           uint32_t now_ms = k_uptime_get_32();
           const uint8_t *data;
           size_t data_len;
           int rc;

           rc = turn_channel_data_parse(&alloc, from, buf, len, now_ms, &peer, &data, &data_len);
           if (rc == -ENOENT) {
                   rc = turn_data_parse(&alloc, from, buf, len, now_ms, &peer, &data, &data_len);
           }
           if (rc == 0) {
                   on_peer_data(net_sad(&peer), data, data_len);
           } else if (rc == -ENOENT) {
                   (void)turn_allocation_on_datagram(&alloc, from, buf, len);
           }
   }

:c:func:`turn_channel_data_parse` returns ``-ENOENT`` for a datagram whose
first byte is not one of a channel number, 64 to 79. A ChannelData message has
no integrity check either, and the client takes it from the address of the
server only. Data that arrives on a channel before its ChannelBind transaction
has succeeded is refused, where :rfc:`8656` section 12 would have it taken.

An allocation holds :kconfig:option:`CONFIG_TURN_MAX_CHANNELS` peers. An entry
keeps its peer for 300 seconds after the binding has run out, and in that time
:c:func:`turn_channel_bind_start` binds that peer only to that channel and
returns ``-ENOSPC`` for another peer if no entry is empty (:rfc:`8656`
section 12). The client counts both times from the start of the transaction.

Failures
========

In :c:enumerator:`TURN_ALLOCATION_FAILED` the ``fail`` member tells why and
``error_code`` has the code of the server's error response, if there was one.

A CreatePermission or ChannelBind transaction that fails leaves the allocation
in :c:enumerator:`TURN_ALLOCATION_ALLOCATED`, with the relayed address, the
permissions and the channel bindings as they were. :c:func:`turn_allocation_next_step` returns
``STUN_TXN_FAILED`` for it, and ``fail`` and ``error_code`` tell why until the
next transaction starts. A 403 (Forbidden) error is the server refusing the
peer (:rfc:`8656` section 10.2).

A ChannelBind transaction that the server does not answer leaves the entries as
they were, although the server may have made or refreshed the binding. A 400
(Bad Request) error to a later ChannelBind request tells that the client and
the server no longer agree on the channels: the allocation is best deleted and
made again (:rfc:`8656` section 12.3).

A 437 (Allocation Mismatch) error to a Refresh, a CreatePermission or a
ChannelBind request tells that the server has the allocation no longer. Its
permissions and channel bindings are gone and it is in :c:enumerator:`TURN_ALLOCATION_FAILED`, or in
:c:enumerator:`TURN_ALLOCATION_RELEASED` if the request was to delete it.

A second 401 error, to a request that carried credentials, is
:c:enumerator:`TURN_ALLOCATION_FAIL_UNAUTHENTICATED`: the server does not accept
the user name or the password.

A request without REQUESTED-ADDRESS-FAMILY gets an IPv4 relayed address
(:rfc:`8656` section 7.2). If the build cannot hold the address the server
allocated, the allocation fails with
:c:enumerator:`TURN_ALLOCATION_FAIL_ADDRESS_FAMILY` while the server keeps it;
:c:func:`turn_refresh_start` with a lifetime of 0 deletes it.

.. _turn_limitations:

Limitations
***********

The following is not part of the client:

* ChannelData messages before the ChannelBind transaction has succeeded.
* More than one peer in a CreatePermission request.
* The ICMP attribute: a Data indication that reports an ICMP packet in place of
  data is refused.
* Sockets. The application owns the socket, resolves the name of the server and
  calls the client when a datagram or the time of a step has come.
* The refresh timers of the allocation, of its permissions and of its channel
  bindings.
* TCP, TLS and DTLS between the client and the server.
* The choice of the address family of the relayed address
  (REQUESTED-ADDRESS-FAMILY, ADDITIONAL-ADDRESS-FAMILY), EVEN-PORT,
  RESERVATION-TOKEN and DONT-FRAGMENT.
* The redirection to another server: a 300 (Try Alternate) error fails the
  allocation like any other error response.
* The OpaqueString profile (:rfc:`8265`).

Testing
*******

The tests under :zephyr_file:`tests/net/lib/turn/` run the client against
responses built with the STUN codec: the challenge and the signed request with
both password algorithms, USERHASH, the stale nonce, the integrity check of the
responses, Refresh and the deletion of the allocation, the permissions with
their lifetime, and the Send and Data indications with IPv4 and IPv6 peers.

API Reference
*************

.. doxygengroup:: turn
