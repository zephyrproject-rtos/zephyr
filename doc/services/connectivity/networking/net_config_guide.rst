.. _network_configuration_guide:

Network Configuration Guide
###########################

.. contents::
    :local:
    :depth: 2

This document describes how various network configuration options can be
set according to available resources in the system.

Network Buffer Configuration Options
************************************

The network buffer configuration options control how much data we
are able to either send or receive at the same time.

:kconfig:option:`CONFIG_NET_PKT_RX_COUNT`
  Maximum amount of network packets we can receive at the same time.

:kconfig:option:`CONFIG_NET_PKT_TX_COUNT`
  Maximum amount of network packet sends pending at the same time.

:kconfig:option:`CONFIG_NET_BUF_RX_COUNT`
  How many network buffers are allocated for receiving data.
  Each net_buf contains a small header and either a fixed or variable
  length data buffer. The :kconfig:option:`CONFIG_NET_BUF_DATA_SIZE`
  is used when :kconfig:option:`CONFIG_NET_BUF_FIXED_DATA_SIZE` is set.
  This is the default setting. The default size of the buffer is 128 bytes.

  With :kconfig:option:`CONFIG_NET_BUF_VARIABLE_DATA_SIZE`, each net_buf data
  portion is allocated from a memory pool and can be the amount of data we have
  received from the network.
  When data is received from the network, it is placed into net_buf data portion.
  Depending on device resources and desired network usage, user can tweak
  the size of the fixed buffer by setting :kconfig:option:`CONFIG_NET_BUF_DATA_SIZE`, and
  the size of the data pool size by setting :kconfig:option:`CONFIG_NET_PKT_BUF_RX_DATA_POOL_SIZE`
  and :kconfig:option:`CONFIG_NET_PKT_BUF_TX_DATA_POOL_SIZE` if variable size buffers are used.

  When using the fixed size data buffers, the memory consumption of network buffers
  can be tweaked by selecting the size of the data part according to what kind of network
  data we are receiving. If one sets the data size to 256, but only receives packets
  that are 32 bytes long, then we are "wasting" 224 bytes for each packet because we
  cannot utilize the remaining data. One should not set the data size too low because
  there is some overhead involved for each net_buf. For these reasons the default
  network buffer size is set to 128 bytes.

  Using variable size data buffers tries to improve memory utilization by
  allocating minimum amount of data we need for the network data. The extra cost
  here is the amount of time that is needed when dynamically allocating the
  buffer from the memory pool.

  The data of a packet is allocated from the pool as one contiguous block. When
  the pool has no free block that is large enough, the allocation fails after its
  timeout, even if the total free memory in the pool would be enough. A small pool
  gets fragmented easily, so leave room in
  :kconfig:option:`CONFIG_NET_PKT_BUF_RX_DATA_POOL_SIZE` and
  :kconfig:option:`CONFIG_NET_PKT_BUF_TX_DATA_POOL_SIZE` above the largest packets
  that have to fit in it at the same time.

  For example, in Ethernet the maximum transmission unit (MTU) size is 1500 bytes.
  If one wants to receive two full frames, then the net_pkt RX count should be set to 2,
  and net_buf RX count to (1500 / 128) * 2 which is 24.
  If TCP is being used, then these values need to be higher because we can queue the
  packets internally before delivering to the application.

:kconfig:option:`CONFIG_NET_BUF_TX_COUNT`
  How many network buffers are allocated for sending data. This is similar setting
  as the receive buffer count but for sending.

:kconfig:option:`CONFIG_NET_PKT_LARGE_DEFAULTS`
  Selects larger defaults for the packet and buffer counts above. It is enabled by
  default for Ethernet drivers, Wi-Fi and the SLIP/TAP interface of QEMU, which carry
  full-size frames. Disable it to save RAM when such an interface moves little traffic,
  for example a Wi-Fi driver used only for scanning.

:kconfig:option:`CONFIG_NET_BUF_ALIGNMENT`
  Alignment of the network buffer data pool, in bytes. The default of 0 aligns to the
  size of a pointer. It applies to fixed-size buffers
  (:kconfig:option:`CONFIG_NET_BUF_FIXED_DATA_SIZE`) only, and aligns the start of the
  pool, so the data of each buffer is aligned only when
  :kconfig:option:`CONFIG_NET_BUF_DATA_SIZE` is a multiple of it. Set it to the
  alignment the DMA of the network driver requires, or to the cache line size to avoid
  partial cache line maintenance for each buffer, and make the data size a multiple of
  it. With variable-size buffers the receive pool does not use it, and the transmit pool
  uses :kconfig:option:`CONFIG_NET_PKT_BUF_TX_DATA_ALLOC_ALIGN_LEN` instead.


Connection Options
******************

:kconfig:option:`CONFIG_NET_MAX_CONN`
  This option tells how many network connection endpoints are supported.
  For example each TCP connection requires one connection endpoint. Similarly
  each listening UDP connection requires one connection endpoint.
  Also various system services like DHCP and DNS need connection endpoints to work.
  The network shell command **net conn** can be used at runtime to see the
  network connection information.

:kconfig:option:`CONFIG_NET_MAX_CONTEXTS`
  Number of network contexts to allocate. Each network context describes a network
  5-tuple that is used when listening or sending network traffic. Each BSD socket in the
  system uses one network context.


Socket Options
**************

:kconfig:option:`CONFIG_ZVFS_POLL_MAX`
  Maximum number of supported poll() entries. One needs to select proper value here depending
  on how many BSD sockets are polled in the system.

:kconfig:option:`CONFIG_ZVFS_OPEN_MAX`
  Maximum number of open file descriptors, this includes files, sockets, special devices, etc.
  One needs to select proper value here depending on how many BSD sockets are created in
  the system.

:kconfig:option:`CONFIG_ZVFS_EVENTFD_MAX`
  Maximum number of ZVFS eventfd's. Several networking subsystems (e.g. the HTTP server,
  CoAP server, LwM2M engine, PTP, SSH and the socket service) allocate an eventfd to wake
  up their poll loop. Each such subsystem declares its requirement through a
  ``CONFIG_ZVFS_EVENTFD_ADD_SIZE_*`` option, and the actual eventfd count is the larger of
  this option and the sum of all those requirements. Only set this option explicitly if an
  application creates additional eventfds on its own.

:kconfig:option:`CONFIG_NET_SOCKETPAIR_BUFFER_SIZE`
  This option is used by socketpair() function. It sets the size of the
  internal intermediate buffer, in bytes. This sets the limit how large
  messages can be passed between two socketpair endpoints.


TLS Options
***********

:kconfig:option:`CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS`
  Maximum number of TLS/DTLS contexts. Each TLS/DTLS connection needs one context.

:kconfig:option:`CONFIG_NET_SOCKETS_TLS_MAX_CREDENTIALS`
  This variable sets maximum number of TLS/DTLS credentials that can be
  used with a specific socket.

:kconfig:option:`CONFIG_NET_SOCKETS_TLS_MAX_CIPHERSUITES`
  Maximum number of TLS/DTLS ciphersuites per socket.
  This variable sets maximum number of TLS/DTLS ciphersuites that can
  be used with specific socket, if set explicitly by socket option.
  By default, all ciphersuites that are available in the system are
  available to the socket.

:kconfig:option:`CONFIG_NET_SOCKETS_TLS_MAX_APP_PROTOCOLS`
  Maximum number of supported application layer protocols.
  This variable sets maximum number of supported application layer
  protocols over TLS/DTLS that can be set explicitly by a socket option.
  By default, no supported application layer protocol is set.

:kconfig:option:`CONFIG_NET_SOCKETS_TLS_MAX_CLIENT_SESSION_COUNT`
  This variable specifies maximum number of stored TLS/DTLS sessions,
  used for TLS/DTLS session resumption.

:kconfig:option:`CONFIG_TLS_MAX_CREDENTIALS_NUMBER`
   Maximum number of TLS credentials that can be registered.
   Make sure that this value is high enough so that all the
   certificates can be loaded to the store.


IPv4/6 Options
**************

:kconfig:option:`CONFIG_NET_IF_MAX_IPV4_COUNT`
   Maximum number of IPv4 network interfaces in the system.
   This tells how many network interfaces there will be in the system
   that will have IPv4 enabled.
   For example if you have two network interfaces, but only one of them
   can use IPv4 addresses, then this value can be set to 1.
   If both network interface could use IPv4, then the setting should be
   set to 2.

:kconfig:option:`CONFIG_NET_IF_MAX_IPV6_COUNT`
   Maximum number of IPv6 network interfaces in the system.
   This is similar setting as the IPv4 count option but for IPv6.


TCP Options
***********

:kconfig:option:`CONFIG_NET_TCP_TIME_WAIT_DELAY`
  How long to wait in TCP *TIME_WAIT* state (in milliseconds).
  To avoid a (low-probability) issue when delayed packets from
  previous connection get delivered to next connection reusing
  the same local/remote ports,
  `RFC 793 <https://www.rfc-editor.org/rfc/rfc793>`_ (TCP) suggests
  to keep an old, closed connection in a special *TIME_WAIT* state for
  the duration of 2*MSL (Maximum Segment Lifetime). The RFC
  suggests to use MSL of 2 minutes, but notes

  *This is an engineering choice, and may be changed if experience indicates
  it is desirable to do so.*

  For low-resource systems, having large MSL may lead to quick
  resource exhaustion (and related DoS attacks). At the same time,
  the issue of packet misdelivery is largely alleviated in the modern
  TCP stacks by using random, non-repeating port numbers and initial
  sequence numbers. Due to this, Zephyr uses much lower value of 1500ms
  by default. Value of 0 disables *TIME_WAIT* state completely.

:kconfig:option:`CONFIG_NET_TCP_RETRY_COUNT`
  Maximum number of TCP segment retransmissions.
  Each retransmission waits for the retransmission timeout (RTO) of the
  connection, which is derived from its round trip time, multiplied by 1.5 for
  each retransmission so far and limited to
  :kconfig:option:`CONFIG_NET_TCP_MAX_RTO`. The last retransmission waits for
  the RTO without backoff, and :kconfig:option:`CONFIG_NET_TCP_RANDOMIZED_RTO`
  makes each wait up to 1.5 times longer.

  With the default value of 9 and an RTO of 200 ms, the connection is closed
  about 15 seconds after the first transmission, or up to 23 seconds with the
  randomization. A larger RTO makes the time longer.
  `RFC 1122 <https://www.rfc-editor.org/rfc/rfc1122>`_ recommends at least
  100 seconds, which takes a value of 14 at an RTO of 200 ms. The
  retransmission counter is 8 bits wide, so the value must be below 256.

  Should a retransmission timeout occur, the receive callback is
  called with :code:`-ETIMEDOUT` error code and the context is dereferenced.

:kconfig:option:`CONFIG_NET_TCP_MAX_SEND_WINDOW_SIZE`
  Maximum sending window size to use.
  This value affects how the TCP selects the maximum sending window
  size. The default value 0 lets the TCP stack select the value
  according to amount of network buffers configured in the system.
  The derived value is a third of the bytes in the TX buffer pool
  (:kconfig:option:`CONFIG_NET_BUF_TX_COUNT` times
  :kconfig:option:`CONFIG_NET_BUF_DATA_SIZE`, or
  :kconfig:option:`CONFIG_NET_PKT_BUF_TX_DATA_POOL_SIZE` with variable size
  buffers), at most 65,535 bytes unless
  :kconfig:option:`CONFIG_NET_TCP_WINDOW_SCALE` is enabled.
  Note that if there are multiple active TCP connections in the system,
  then this value might require finetuning (lowering), otherwise multiple
  TCP connections could easily exhaust net_buf pool for the queued TX data.

:kconfig:option:`CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE`
  Maximum receive window size to use.
  This value defines the maximum TCP receive window size. Increasing
  this value can improve connection throughput, but requires more
  receive buffers available in the system for efficient operation.
  The default value 0 lets the TCP stack select the value
  according to amount of network buffers configured in the system:
  a third of the bytes in the RX buffer pool, at most 65,535 bytes unless
  :kconfig:option:`CONFIG_NET_TCP_WINDOW_SCALE` is enabled.

  The ``SO_SNDBUF`` and ``SO_RCVBUF`` socket options limit the windows of a single
  socket.

:kconfig:option:`CONFIG_NET_TCP_WINDOW_SCALE`
  Enables TCP window scaling (`RFC 7323 <https://www.rfc-editor.org/rfc/rfc7323>`_).
  When the peer supports it too, the send and receive windows can be larger than
  65,535 bytes, up to the two options above. The receive window scale is chosen when
  the connection is opened, so ``SO_RCVBUF`` has to be set before ``connect()`` or
  ``listen()`` to get a receive window above 65,535 bytes. The buffer pools have to
  be large enough to back the windows.

:kconfig:option:`CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT`
  The retransmission timeout (RTO) of each connection is derived from its round trip
  time (`RFC 6298 <https://www.rfc-editor.org/rfc/rfc6298>`_). This initial value is
  used until the first round trip time has been measured.

:kconfig:option:`CONFIG_NET_TCP_MIN_RTO`
  Lower limit of the derived RTO. A lower value recovers faster from a loss on a
  short path, at the risk of retransmitting data that was only delayed.

:kconfig:option:`CONFIG_NET_TCP_MAX_RTO`
  Upper limit of the RTO, including the backoff of the retransmissions.

:kconfig:option:`CONFIG_NET_TCP_SACK`
  Selective acknowledgments (`RFC 2018 <https://www.rfc-editor.org/rfc/rfc2018>`_),
  enabled by default. With :kconfig:option:`CONFIG_NET_TCP_SACK_SEND` the stack
  retransmits only the data the peer has not reported, and with
  :kconfig:option:`CONFIG_NET_TCP_SACK_RECV` it reports the out-of-order data it holds
  in the receive queue, which needs
  :kconfig:option:`CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT` to be larger than 0.

:kconfig:option:`CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT`
  How long to queue received data (in ms).
  If we receive out-of-order TCP data, we queue it. This value tells
  how long the data is kept before it is discarded if we have not been
  able to pass the data to the application. If set to 0, then receive
  queueing is not enabled. The value is in milliseconds.

  Note that we only queue data sequentially in current version i.e.,
  there should be no holes in the queue. For example, if we receive
  SEQs 5,4,3,6 and are waiting SEQ 2, the data in segments 3,4,5,6 is
  queued (in this order), and then given to application when we receive
  SEQ 2. But if we receive SEQs 5,4,3,7 then the SEQ 7 is discarded
  because the list would not be sequential as number 6 is be missing.


Traffic Class Options
*********************

It is possible to configure multiple traffic classes (queues) when receiving
or sending network data. Each traffic class queue is implemented as a thread
with different priority. This means that higher priority network packet can
be placed to a higher priority network queue in order to send or receive it
faster or slower. Because of thread scheduling latencies, in practice the
fastest way to send a packet out, is to directly send the packet without
using a dedicated traffic class thread. This is why by default the
:kconfig:option:`CONFIG_NET_TC_TX_COUNT` option is set to 0 if userspace is
not enabled. If userspace is enabled, then the minimum TX traffic class
count is 1. Reason for this is that the userspace application does not
have enough permissions to deliver the message directly.

In receiving side, it is recommended to have at least one receiving traffic
class queue. Reason is that typically the network device driver is running
in IRQ context when it receives the packet, in which case it should not try
to deliver the network packet directly to the upper layers, but to place
the packet to the traffic class queue. If the network device driver is not
running in IRQ context when it gets the packet, then the RX traffic class
option :kconfig:option:`CONFIG_NET_TC_RX_COUNT` could be set to 0.

With more than one traffic class in a direction, the packets of
:kconfig:option:`CONFIG_NET_PKT_RX_COUNT` or :kconfig:option:`CONFIG_NET_PKT_TX_COUNT`
are divided evenly between its queues, so each queue can hold only its share of them.

:kconfig:option:`CONFIG_NET_TC_THREAD_PREEMPTIVE`
  By default (:kconfig:option:`CONFIG_NET_TC_THREAD_COOPERATIVE`) the traffic class
  threads are cooperative, at the lowest cooperative priorities. With this option they
  are preemptive, at the highest preemptive priorities, starting from 0. The higher
  traffic classes get the higher priorities.

:kconfig:option:`CONFIG_NET_TC_THREAD_PRIO_CUSTOM`
  Sets the thread priorities explicitly:
  :kconfig:option:`CONFIG_NET_TC_RX_THREAD_BASE_PRIO` and
  :kconfig:option:`CONFIG_NET_TC_TX_THREAD_BASE_PRIO` are the priority of the lowest
  traffic class, and each higher class runs
  :kconfig:option:`CONFIG_NET_TC_RX_THREAD_PRIO_SPREAD` or
  :kconfig:option:`CONFIG_NET_TC_TX_THREAD_PRIO_SPREAD` levels above the one below it.
  These are not thread priorities but levels within the cooperative or preemptive range
  of the selected thread type, as passed to ``K_PRIO_COOP()`` or ``K_PRIO_PREEMPT()``,
  with 0 the highest. The base has to be at least the spread times one less than the
  number of traffic classes, so that no class gets a negative level.
  The priority relative to the network driver's own receive thread matters: see the
  driver's Kconfig options for its priority, which many drivers also give as such a
  level.


Stack Size Options
******************

There several network specific threads in a network enabled system.
Some of the threads might depend on a configure option which can be
used to enable or disable a feature. Each thread stack size is optimized
to allow normal network operations.

The network management API is using a dedicated thread by default. The thread
is responsible to deliver network management events to the event listeners that
are setup in the system if the :kconfig:option:`CONFIG_NET_MGMT` and
:kconfig:option:`CONFIG_NET_MGMT_EVENT` options are enabled.
If the options are enabled, the user is able to register a callback function
that the net_mgmt thread is calling for each network management event.
By default the net_mgmt event thread stack size is rather small.
The idea is that the callback function does minimal things so that new
events can be delivered to listeners as fast as possible and they are not lost.
The net_mgmt event thread stack size is controlled by
:kconfig:option:`CONFIG_NET_MGMT_EVENT_STACK_SIZE` option, and the number of
events that can wait for delivery by
:kconfig:option:`CONFIG_NET_MGMT_EVENT_QUEUE_SIZE`. It is recommended
to not do any blocking operations in the callback function.

The network stack runs its timers and deferred work, for example the DHCP clients, Neighbor
Discovery, address conflict detection, address and route lifetimes and DNS query timeouts, on the
dedicated ``net_workq`` work queue thread if :kconfig:option:`CONFIG_NET_DEDICATED_WORKQUEUE` is
enabled, which it is by default for the native network stack. The work sends packets and, if
:kconfig:option:`CONFIG_NET_MGMT_EVENT_DIRECT` is enabled, runs the network management event
callbacks for the events it raises, so :kconfig:option:`CONFIG_NET_DEDICATED_WORKQUEUE_STACK_SIZE`
must allow for both. If the option is disabled, the system work queue runs this work instead.
With :kconfig:option:`CONFIG_NET_MGMT_EVENT_NET_WORKQUEUE`, the network management event callbacks
run on the same work queue instead of the net_mgmt thread, and the stack size must allow for them
too.

The network thread stack utilization can be monitored from kernel shell by
the **kernel threads** command.
