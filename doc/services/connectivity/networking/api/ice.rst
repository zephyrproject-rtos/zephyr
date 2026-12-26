.. _ice_interface:

ICE
###

.. contents::
    :local:
    :depth: 2

Overview
********

Interactive Connectivity Establishment (ICE, :rfc:`8445`) finds a path for UDP
datagrams between two devices, each of which may be behind a NAT. The two
agents tell each other their candidates, the transport addresses each of them
may be reached at, over a channel of the application, the signalling. Each
agent then sends a connectivity check, a Binding request of
:ref:`STUN <stun_interface>`, from every candidate of its own to every candidate
of the peer; a pair of candidates whose check is answered is a valid pair. One
agent has the controlling role and nominates one valid pair, which both agents
then use for the data of the application.

The agent is a full implementation for one data stream with one component. It
takes the addresses of the sockets of the application as its host candidates,
pairs them with the candidates of the peer, runs the checks with their
retransmissions, answers the checks of the peer, resolves a conflict of the
roles, nominates a pair as the controlling agent and keeps the selected pair
alive. What is not part of it is listed in :ref:`ice_limitations`.

The agent does no I/O and has no clock, as the Binding transaction of the STUN
library: the application owns the sockets, sends what it is told to send, feeds
in what it receives and says what time it is. It is built on the message codec
and the retransmission timer of the STUN library.

.. note::

   This library is marked :ref:`experimental <api_lifecycle_experimental>`. The
   API and the Kconfig options may change between releases.

Configuration
*************

Enable the agent with :kconfig:option:`CONFIG_ICE`, which needs
:kconfig:option:`CONFIG_STUN`. A minimal ``prj.conf`` is:

.. code-block:: kconfig

   CONFIG_NETWORKING=y
   CONFIG_STUN=y
   CONFIG_ICE=y

Candidates and pairs
   :kconfig:option:`CONFIG_ICE_MAX_LOCAL_CANDIDATES` and
   :kconfig:option:`CONFIG_ICE_MAX_REMOTE_CANDIDATES`, 8 each by default, and
   :kconfig:option:`CONFIG_ICE_MAX_PAIRS`, 16 by default. When more pairs form
   than the agent holds, the ones of the lowest priority are left out
   (:rfc:`8445` section 6.1.2.5). The options set the size of
   :c:struct:`ice_agent`.

Credentials
   :kconfig:option:`CONFIG_ICE_UFRAG_MAX_LEN` and
   :kconfig:option:`CONFIG_ICE_PASSWORD_MAX_LEN`, 32 characters each by
   default: the longest username fragment and password an agent takes, its own
   and the ones of the peer. The options set the size of :c:struct:`ice_agent`,
   and the first one that of :c:macro:`ICE_AGENT_MSG_SIZE`.

Connectivity checks
   :kconfig:option:`CONFIG_ICE_MAX_TRANSACTIONS`, 16 by default: the checks of
   an agent that wait for a response at a time.
   :kconfig:option:`CONFIG_ICE_CHECK_MAX_TRANSMITS`, 7 by default, and
   :kconfig:option:`CONFIG_ICE_CHECK_FINAL_WAIT_RTO`, 16 by default, are the Rc
   and Rm of :rfc:`8489` section 6.2.1 for the checks. The first
   retransmission timeout of a check is 500 ms or more: it grows with the number
   of pairs (:rfc:`8445` section 14.3). With the defaults and a timeout of
   500 ms a check that gets no answer fails after 39.5 seconds. The
   retransmission options of the STUN library do not apply to the checks.

Nomination
   :kconfig:option:`CONFIG_ICE_NOMINATION_WAIT_MS`, 2000 by default: how long
   the controlling agent waits for a pair of a higher priority after its first
   valid pair, see :ref:`ice_nomination`.

Address families
   :kconfig:option:`CONFIG_NET_IPV4` and :kconfig:option:`CONFIG_NET_IPV6`, for
   the addresses of the candidates. A candidate of a family that is not enabled
   is refused with ``-EAFNOSUPPORT``.

Random numbers
   The agent draws the transaction ids of its checks from
   :c:func:`sys_csrand_get`, so the board needs an entropy source.

Usage
*****

Setting up an agent
===================

An agent is a :c:struct:`ice_agent` of the application.
:c:func:`ice_agent_init` gives it its role, its tiebreaker and its
credentials, a username fragment and a password. The application makes all
three from a cryptographically secure random generator: the username fragment
has 4 characters or more and the password 22 or more (:rfc:`8445` section
5.3), of the characters the signalling takes. The agent checks their length
only. The agent that started the session is the controlling one
(:rfc:`8445` section 6.1.1).

:c:func:`ice_agent_add_local_candidate` adds a host candidate: the address and
port a UDP socket of the application is bound to. The application numbers its
sockets, and the agent names a socket by that number, the base, wherever it
tells where to send or asks where a datagram arrived. The candidate of the
socket with the lower number has the higher priority.

In the example ``random_string()`` stands for the generator of the
credentials, and ``signal_credentials()`` and ``signal_candidate()`` for what
sends them to the peer:

.. code-block:: c

   #include <zephyr/kernel.h>
   #include <zephyr/net/ice.h>
   #include <zephyr/random/random.h>

   static struct ice_agent agent;

   /* bound: the address and port the socket number 0 is bound to. */
   int start(bool controlling, const struct net_sockaddr *bound)
   {
           char ufrag[8 + 1];
           char password[24 + 1];
           struct ice_candidate candidate;
           uint64_t tiebreaker;
           int rc;

           if (sys_csrand_get(&tiebreaker, sizeof(tiebreaker)) != 0) {
                   return -EIO;
           }
           random_string(ufrag, sizeof(ufrag));
           random_string(password, sizeof(password));

           rc = ice_agent_init(&agent, controlling, tiebreaker, ufrag, password);
           if (rc != 0) {
                   return rc;
           }
           rc = ice_agent_add_local_candidate(&agent, 0U, bound);
           if (rc < 0) {
                   return rc;
           }

           signal_credentials(ufrag, password);
           for (uint8_t i = 0U; ice_agent_local_candidate(&agent, i, &candidate) == 0; i++) {
                   signal_candidate(&candidate);
           }
           return 0;
   }

:c:func:`ice_agent_local_candidate` gives a candidate as the peer needs it:
its type, address, priority and foundation. How these are written for the peer,
in SDP for example, is the matter of the signalling.

What the peer signalled goes to
:c:func:`ice_agent_set_remote_credentials` and
:c:func:`ice_agent_add_remote_candidate`. A candidate of the peer is paired
with the local candidates of its address family, and an IPv6 link-local
address with a link-local one only. Candidates of the peer may be added while
the checks go on, and in any order with the credentials: the agent starts no
check before it has the credentials of the peer, and it answers the checks of
the peer from the beginning.

.. code-block:: c

   /* The peer signalled its credentials. */
   int on_remote_credentials(const char *ufrag, const char *password)
   {
           return ice_agent_set_remote_credentials(&agent, ufrag, password);
   }

   /* The peer signalled a candidate. */
   int on_remote_candidate(const struct ice_candidate *candidate)
   {
           int rc = ice_agent_add_remote_candidate(&agent, candidate);

           return (rc < 0) ? rc : 0;
   }

Running the agent
=================

:c:func:`ice_agent_next_step` says what to do now, and
:c:func:`ice_agent_on_datagram` takes what a socket received. In the example
``send_datagram()`` and ``receive_datagram()`` stand for the sockets of the
application and ``on_peer_data()`` for what it does with the data of the peer:

.. code-block:: c

   void run(void)
   {
           static uint8_t tx[ICE_AGENT_MSG_SIZE];
           static uint8_t reply[ICE_AGENT_MSG_SIZE];
           static uint8_t buf[1280];
           struct net_sockaddr_storage from;
           struct ice_step step;
           struct ice_rx rx;
           uint8_t base;
           int len;

           for (;;) {
                   if (ice_agent_next_step(&agent, k_uptime_get_32(), tx, sizeof(tx), &step) !=
                       0) {
                           return;
                   }
                   if (step.action == ICE_STEP_SEND) {
                           send_datagram(step.base, net_sad(&step.to), tx, step.len);
                           continue;
                   }

                   /* A datagram and the number of its socket, or 0 when the time of an
                    * ICE_STEP_WAIT has come or the application has something for the
                    * agent. With ICE_STEP_IDLE there is no such time.
                    */
                   len = receive_datagram(&base, &from, buf, sizeof(buf),
                                          (step.action == ICE_STEP_WAIT) ? &step.wait_until_ms
                                                                         : NULL);
                   if (len <= 0) {
                           continue;
                   }
                   if (ice_agent_on_datagram(&agent, base, net_sad(&from), buf, (size_t)len,
                                             k_uptime_get_32(), reply, sizeof(reply), &rx) != 0) {
                           /* Not for the agent, or not valid: dropped. */
                           continue;
                   }
                   if (rx.action == ICE_RX_REPLY) {
                           send_datagram(base, net_sad(&from), reply, rx.reply_len);
                   } else if (rx.action == ICE_RX_DATA) {
                           on_peer_data(buf, (size_t)len);
                   }
           }
   }

The loop asks for the next step after every datagram it has sent, after every
datagram it has received and when the time of a wait has come. A step of
:c:enumerator:`ICE_STEP_IDLE` has no time: the agent has nothing to do until a
datagram arrives or the application gives it a candidate or the credentials of
the peer, after which the application asks for the next step again.

The calls on one agent must not run at the same time. What the signalling
brings and what the application sends to the peer therefore goes through the
thread of the loop, which ``receive_datagram()`` wakes for it, or every call on
the agent is made under one lock.

The loop goes on once a pair is selected: the agent keeps answering the checks
of the peer and sends its keepalives.

The reply of an :c:enumerator:`ICE_RX_REPLY` goes to the address the datagram
came from, from the socket it arrived on.

The agent starts a check every 50 ms (:rfc:`8445` section 14.2). A check of
the agent and the response to it are signed with the password of the peer, a
check of the peer and the reply of the agent with the password of the agent
(:rfc:`8445` section 7.2.2). A STUN message that is not signed so, or is of
another method than Binding, is refused with ``-EBADMSG``.

Roles
=====

If both agents start in the same role, the checks tell: the agent with the
greater tiebreaker is the controlling one from then on
(:rfc:`8445` section 7.3.1.1). :c:func:`ice_agent_is_controlling` tells the
role an agent has now.

.. _ice_nomination:

Nomination and the selected pair
================================

:c:func:`ice_agent_state` is :c:enumerator:`ICE_AGENT_RUNNING` until a pair is
selected. The controlling agent nominates the valid pair of the highest
priority as soon as no pair of a higher priority is left to check, and
:kconfig:option:`CONFIG_ICE_NOMINATION_WAIT_MS` after it got its first valid
pair at the latest. It nominates one pair, with a check that carries
USE-CANDIDATE (:rfc:`8445` section 8.1.1). With the option at 0 the first
valid pair is nominated: the agents connect sooner, and may keep a path of a
lower priority where a better one would have answered later.

When the nominating check has succeeded, the agent of either role is in
:c:enumerator:`ICE_AGENT_COMPLETED`: it starts no more checks, and the pair is
the selected one.

Data
====

:c:func:`ice_agent_data_route` tells the socket and the address the data of
the application goes to: the selected pair, or before one is selected the
valid pair of the highest priority (:rfc:`8445` section 12.1). It returns
``-ENOTCONN`` while no pair is valid.

.. code-block:: c

   int send_to_peer(const uint8_t *data, size_t len)
   {
           struct net_sockaddr_storage to;
           uint8_t base;
           int rc;

           rc = ice_agent_data_route(&agent, k_uptime_get_32(), &base, &to);
           if (rc != 0) {
                   return rc;
           }
           send_datagram(base, net_sad(&to), data, len);
           return 0;
   }

The agent takes each call of :c:func:`ice_agent_data_route` for a datagram that
is sent, and puts off its keepalive: the function is called for a datagram that
is sent then, not to look at the route. When the selected pair has carried
nothing for 15 seconds, :c:func:`ice_agent_next_step` sends a Binding
indication on it (:rfc:`8445` section 11).

A datagram that is no STUN message is the data of the application,
:c:enumerator:`ICE_RX_DATA`, if it comes from the address of a candidate of
the peer, on whatever pair (:rfc:`8445` section 12.2). The data stays in the
buffer of the application; the agent does not change it. A datagram that has
the header of a STUN message is never data, so the protocol of the application
has to tell its datagrams from STUN messages, as :rfc:`7983` does for DTLS and
RTP.

The agent does not authenticate the data: whoever can send a datagram with the
address of a candidate of the peer can pass data for that of the peer. The
protocol that runs over the pair protects itself.

Failures
========

An agent is in :c:enumerator:`ICE_AGENT_FAILED` when every pair it has was
checked and none is valid, or when the check that was to nominate a pair has
failed. :c:func:`ice_agent_next_step` then gives
:c:enumerator:`ICE_STEP_IDLE`.

An agent that has no pairs is in :c:enumerator:`ICE_AGENT_RUNNING`: it waits
for candidates. An agent whose pairs have all failed checks again when it is
given one more candidate of the peer that forms a pair. After a nomination
that failed the agent stays failed.

A session is not restarted inside an agent: the application makes new
credentials, sets the agent up again with :c:func:`ice_agent_init` and signals
again.

:c:func:`ice_agent_on_datagram` returns an error for a datagram the agent does
not take, and changes nothing: ``-EBADMSG`` for a STUN message that is
malformed, not a Binding message or not signed as it has to be, ``-ENOENT``
for a response to no check of the agent and for data from an address that is
no candidate of the peer.

.. _ice_limitations:

Limitations
***********

The following is not part of the agent:

* Server-reflexive and relayed candidates of its own: the agent gathers
  nothing and has host candidates only. The candidates of the peer are of any
  type.
* Sockets and the signalling. The application owns the sockets, exchanges the
  candidates and the credentials with the peer and calls the agent when a
  datagram or the time of a step has come.
* The generation of the username fragment, the password and the tiebreaker.
* More than one data stream, and more than one component in a stream.
* TCP candidates (:rfc:`6544`) and mDNS candidates.
* The lite implementation (:rfc:`8445` section 2.5).
* The restart of a session inside an agent.
* Consent freshness (:rfc:`7675`): the agent does not notice that the selected
  pair has stopped working.
* A timeout of the session: a controlled agent whose peer nominates no pair
  stays in :c:enumerator:`ICE_AGENT_RUNNING`.
* The end-of-candidates indication of Trickle ICE (:rfc:`8838`).
* Another pair after the first nomination: the agent concludes with the first
  pair that is nominated, where a peer of :rfc:`5245` may nominate a better
  one later (:rfc:`8445` section 8.3.1).
* The pacing of the checks across the agents of a device: each agent starts a
  check every 50 ms on its own.

Testing
*******

The tests under :zephyr_file:`tests/net/lib/ice/` cover the priorities and
foundations of the candidates, the checklist with its triggered checks, the
messages of the checks against the sample messages of :rfc:`5769`, and two
agents joined by a simulated network: with and without a NAT, with lost
datagrams, with both agents in the same role, with two sockets and with the
wait before the nomination.

API Reference
*************

.. doxygengroup:: ice
