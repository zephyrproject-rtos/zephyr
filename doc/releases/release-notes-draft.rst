:orphan:

..
  What goes here: new capabilities, major improvements and changes that
  materially affect users, with what changed and why it matters. See
  https://docs.zephyrproject.org/latest/releases/index.html#release-documentation
..
  Not here: lists of new, deprecated or removed APIs, Kconfig options,
  bindings, boards, drivers or samples. They are generated into the change
  inventory at release time. Not here either: bug fixes and minor changes,
  they are in the git log; and anything that requires the user to change their
  application, that goes in the migration guide.
..
  If you are describing a feature or functionality, consider adding it to the
  actual project documentation rather than the release notes, so that the
  information does not get lost in time, and link to it from here.

.. _zephyr_4.6:

Zephyr 4.6.0 (Working Draft)
############################

We are pleased to announce the release of Zephyr version 4.6.0.

Major enhancements with this release include:

An overview of the changes required or recommended when migrating your application from Zephyr
v4.5.0 to Zephyr v4.6.0 can be found in the separate :ref:`migration guide<migration_4.6>`.

The following sections describe the notable changes by component.

Security Vulnerability Related
******************************

..
  API changes with a user impact: describe the capability here and the
  required adaptation in the migration guide. The lists of new, deprecated and
  removed APIs and options, boards, shields, drivers and samples are generated
  into the change inventory at release time.

Architectures
*************

* ARM64

  * UEFI firmware can start Zephyr as an EFI application, the way it starts Linux.
    :kconfig:option:`CONFIG_BUILD_OUTPUT_EFI` adds a PE/COFF header and a stub to
    ``zephyr.bin``. The stub copies the image to its link address, exits boot
    services and keeps the UEFI memory map for ``arm64_efi_boot_info_get()``.

Libraries / Subsystems
**********************

* Architectures

  * arm64: the x19-x28 callee-saved registers are now captured in the exception
    stack frame on the paths that may dump or unwind it (synchronous faults,
    SError, kernel oops and syscall entry) and are included in the coredump
    architecture block, version 3, when
    :kconfig:option:`CONFIG_EXTRA_EXCEPTION_INFO` is enabled. The gdbstub
    coredump decoder was updated accordingly.
  * xtensa: on cores with an MPU, the reset vector programs the MPU from an
    ``__xt_mpu_init_table`` / ``__xt_mpu_init_table_size`` table when the SoC or
    application provides one, as the Cadence XTOS reset vector does, instead of
    always setting up the default map.

  * RV64 RAM images can carry a :ref:`RISC-V boot Image header <riscv-boot-image>`
    for loaders such as Xen.

  * RISC-V supervisor-mode software can query the active SBI provider for
    its version and supported extensions, including when using Zephyr's
    built-in machine-mode runtime.
    Applications without a UART can route :c:func:`printk` and stdout through
    an external SBI provider. When both options are enabled and available,
    Zephyr prefers the debug console (:kconfig:option:`CONFIG_RISCV_SBI_DBCN_CONSOLE`)
    over legacy putchar (:kconfig:option:`CONFIG_RISCV_SBI_LEGACY_CONSOLE`).

  * riscv: On ESP32-P4 v3.x, several threads can use the PIE vector registers and the
    hardware loop registers when
    :kconfig:option:`CONFIG_RISCV_CUSTOM_ESPRESSIF_PIE_SHARING` is enabled. Both are enabled
    for a thread on its first use, and PIE registers are switched lazily between threads.

  * xtensa: Thread-local storage can now be used on cores without a THREADPTR
    register, such as sample_controller32, by enabling
    :kconfig:option:`CONFIG_XTENSA_EMULATED_TLS`. Userspace is not supported in
    this mode. The option also enables thread-local storage with xt-clang, which
    only supports emulated TLS.

  * xtensa: :c:func:`barrier_dsync_fence_full` now emits ``EXTW`` and
    :c:func:`barrier_isync_fence_full` ``ISYNC``, and the barrier API emits
    fences with XCC too.

  * xtensa: Suspend-to-RAM (:kconfig:option:`CONFIG_PM_S2RAM`) is now supported on
    single-core Xtensa targets that build the Zephyr reset vector.

* Base64

  * :c:func:`base64url_encode` and :c:func:`base64url_decode` for the URL and filename safe
    alphabet of RFC 4648 section 5.

* Bluetooth

  * Added a HID Service server (:kconfig:option:`CONFIG_BT_HIDS`), the service
    the HID Device role of the HID over GATT Profile is built on, with a
    ``hids`` Bluetooth shell command set
    (:kconfig:option:`CONFIG_BT_HIDS_SHELL`). It tracks the
    Protocol Mode and the Suspend state of each Host, read with
    :c:func:`bt_hids_protocol_mode_get` and :c:func:`bt_hids_suspend_state_get`,
    and has the Boot Keyboard and Boot Mouse Reports, which the HID Service makes
    mandatory for a keyboard and for a mouse.
  * Added the HID Host of the HID over GATT Profile
    (:kconfig:option:`CONFIG_BT_HOGP_HOST`), for now part of the Report Host
    role: it discovers the HID Service of a HID Device, receives its Input
    Reports and reads and writes its Reports.
  * :c:func:`bt_addr_matches_irk` is now public, so a scanner can check whether a
    resolvable private address was generated from an IRK it holds.
  * PACS exposes the audio locations through :c:func:`bt_pacs_get_location` and
    reports changes to a registered :c:struct:`bt_pacs_cb`.
  * :c:func:`bt_l2cap_server_unregister` removes a registered L2CAP server.
  * The host can request the lowest ACL frame space on connection establishment, for any
    combination of the 1M, 2M and Coded PHYs
    (:kconfig:option:`CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_1M`,
    :kconfig:option:`CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_2M`,
    :kconfig:option:`CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_CODED`), selectable per role
    (:kconfig:option:`CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_CENTRAL`,
    :kconfig:option:`CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_PERIPHERAL`).
  * :c:member:`bt_gatt_cb.execute_write_ended` tells the application how an Execute
    Write Request ended: whether the client's prepared values were written, cancelled,
    or discarded after a write failed.
  * Added experimental support for Decision-Based Advertising Filtering
    (:kconfig:option:`CONFIG_BT_DECISION_BASED_ADV_FILTERING`), see :c:group:`bt_le_decision`.
  * The Host supports the non-paired security model of Bluetooth Core Specification 7.0
    (:kconfig:option:`CONFIG_BT_TAK`): an application that authenticates the peer itself encrypts
    the connection with its own key, without pairing and without
    :kconfig:option:`CONFIG_BT_SMP`. See :ref:`bluetooth_le_host`.
  * With :kconfig:option:`CONFIG_BT_GATT_DEFERRED_RSP` (experimental), a GATT
    server can respond to a read or write request after the attribute method has
    returned, for an attribute whose value it cannot produce right away, see
    :ref:`bt_gatt`.
  * With :kconfig:option:`CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE` (experimental) the Host uses the
    encryption commands and events of Bluetooth Core Specification 7.0 when the Controller
    supports them, which report the MIC length and the use of the Encryption Key Schedule. The
    Host reports the MIC length of a connection in :c:member:`bt_security_info.mic_length`, which
    only exists with this option. With a Controller in the same build, the option needs that
    Controller to support the Encryption Key Schedule.
  * The ``bt_mcp_media_control_server_`` API controls the local media player and
    replaces the removed ``media_proxy_`` API, see the :ref:`migration guide
    <migration_4.6>`.
  * With :kconfig:option:`CONFIG_BT_CLASSIC` the Host also runs on BR/EDR-only and
    on LE-only Controllers, so one build serves whichever transports the
    Controller supports. The APIs of a transport the Controller does not
    support return ``-ENOTSUP``.
  * GATT over BR/EDR (:kconfig:option:`CONFIG_BT_ATT_BR`): the GATT client and
    server work on BR/EDR connections, over an ATT bearer on the ATT PSM. See
    :ref:`bt_gatt_over_br`.
  * SCO voice data can be sent and received over HCI
    (:kconfig:option:`CONFIG_BT_VOICE_OVER_HCI`), so a Classic application can process
    call audio in the host without a PCM connection to the controller. See :ref:`bt_sco`.

* Display

  * Display timings can be read and set at runtime with
    :c:func:`display_get_timing` and :c:func:`display_set_timing`.

* DFU

  * Added :kconfig:option:`CONFIG_MCUBOOT_ACTIVE_SLOT_FROM_BLINFO` to determine the active image
    slot at runtime via MCUboot blinfo retention data. This option is required (and enabled by
    default) for RAM_LOAD bootloader modes. (:github:`120323`)

  * Deprecated :c:func:`boot_fetch_active_slot` in favor of :c:func:`boot_fetch_active_slot_area_id`
    (:github:`120323`).

* FIDO2

  * Added a PSA Protected Storage backend, enabled with
    :kconfig:option:`CONFIG_FIDO2_STORAGE_PSA_PROTECTED_STORAGE`.

* I2S

  * Added :c:func:`i2s_get_state`, which reports the current state of an I2S stream.
    Drivers that do not implement it return :c:enumerator:`I2S_STATE_UNKNOWN`.

* I3C

  * The requested tCAS (clock after START) is configurable through
    :c:member:`i3c_config_controller.tcas_ps` and the ``tcas-ps`` controller
    Devicetree property.

* Interrupts

  * :kconfig:option:`CONFIG_MAX_IRQ_PER_2ND_LEVEL_AGGREGATOR` and
    :kconfig:option:`CONFIG_MAX_IRQ_PER_3RD_LEVEL_AGGREGATOR` size the 2nd and 3rd level
    aggregator windows in the software ISR table independently. Both default to
    :kconfig:option:`CONFIG_MAX_IRQ_PER_AGGREGATOR`.

* Libc

  * ``zephyr_write_stdout()`` no longer converts LF to CRLF. Backends that
    convert on their own, such as the UART and EFI consoles, now receive a
    single LF and emit one CRLF. With Newlib, ARCMWDT and the Picolibc POSIX
    ``write()`` path the duplicated carriage return (CR CR LF) is gone;
    Picolibc's ``printf()`` output is unchanged.

  * ``printf()`` output to backends that pass bytes through, such as RTT, RAM
    console, semihosting, the IPM console sender, WCH SDI, whisper and the
    Bluetooth monitor, is now LF-only, matching ``printk()``.

* LoRaWAN

  * The native backend now supports the KR920, AS923, US915, RU864, AU915 and
    IN865 regions (:kconfig:option:`CONFIG_LORAWAN_REGION_KR920`,
    :kconfig:option:`CONFIG_LORAWAN_REGION_AS923`,
    :kconfig:option:`CONFIG_LORAWAN_REGION_US915`,
    :kconfig:option:`CONFIG_LORAWAN_REGION_RU864`,
    :kconfig:option:`CONFIG_LORAWAN_REGION_AU915`,
    :kconfig:option:`CONFIG_LORAWAN_REGION_IN865`).
  * The LoRaWAN services restore the device class that was in use before a
    multicast class C session started, instead of always reverting to class A.
    The current class can be read with :c:func:`lorawan_get_class`.

* MCUmgr

  * The UDP SMP transport can require a client certificate on its DTLS connections
    (:kconfig:option:`CONFIG_MCUMGR_TRANSPORT_UDP_DTLS_CLIENT_AUTH`), so that only clients
    signed by the CA the application provides can send SMP commands.

* Management

  * MCUmgr: an application can connect a bridge between two SMP transports with
    :c:func:`transport_mgmt_connect_bridge`, as the transport management connect command does.

* Mbed TLS

  * :kconfig:option:`CONFIG_MBEDTLS_SSL_CLI_C`
  * :kconfig:option:`CONFIG_MBEDTLS_SSL_SRV_C`

  * Mbed TLS was updated to version 4.1.2. Release notes (including security fixes) can be found
    `here <https://github.com/Mbed-TLS/mbedtls/releases/tag/mbedtls-4.1.2>`_.

  * TF-PSA-Crypto was updated to version 1.1.2. Release notes (including security fixes) can be
    found `here <https://github.com/Mbed-TLS/TF-PSA-Crypto/releases/tag/tf-psa-crypto-1.1.2>`_.

* MIDI

  * Added a transport-independent MIDI 1.0 byte-stream to UMP translation library
    (:kconfig:option:`CONFIG_MIDI2_MIDI1_UMP`, ``<zephyr/audio/midi1_ump.h>``) supporting
    running status, interleaved System Real-Time messages, SysEx7 framing, and 14-bit value
    helpers.

* Network buffers

  * :c:macro:`NET_BUF_POOL_FIXED_ALIGN_DEFINE` defines a fixed pool whose buffer data is aligned
    to a given alignment. The data of heap pool buffers is now aligned for any type
    (``max_align_t``), which costs a few bytes of heap per buffer.

* Memory Management

  * The memref API provides reference counted memory allocations that can have several
    simultaneous owners (see :ref:`memref`).

* Networking

  * ARP: the number of packets queued for an unresolved neighbour is now bounded by
    :kconfig:option:`CONFIG_NET_ARP_PENDING_MAX` (default 3). When the queue is full,
    the oldest queued packet is dropped, so an unreachable neighbour can no longer
    exhaust the global TX net_pkt pool.
  * IPv6 Neighbor Discovery: the number of packets queued for an unresolved
    neighbour is now bounded by
    :kconfig:option:`CONFIG_NET_IPV6_ND_PENDING_MAX` (default 3). When the
    queue is full, the oldest queued packet is dropped, so an unreachable
    neighbour can no longer exhaust the global TX net_pkt pool.
  * CoAP: :c:func:`coap_find_unrecognized_critical_option` finds the first critical option of
    a message that is not in a list of recognized ones, so that the message can be rejected
    as :rfc:`7252` requires.
  * Applications can listen for :c:macro:`NET_EVENT_IF_ATTACHMENT_CHANGED` to
    detect a change of network attachment while a link remains usable. The
    ESP32 Wi-Fi driver reports this event after a successful roam to a different
    access point while the interface stays operational.
  * :kconfig:option:`CONFIG_NET_DHCPV6_START_ON_RA` starts the DHCPv6 client
    automatically from the M and O flags of received Router Advertisements, in
    stateful mode with the M flag and in stateless mode (Information-request
    only) with the O flag.
  * Ethernet interfaces can authenticate to the network with IEEE 802.1X and EAP-TLS. The
    interface stays dormant until the bridge port is authorized. See
    :ref:`ethernet_8021x_interface` and :ref:`eap_peer_interface`.
  * An L2 or a virtual interface whose received frames start with an Ethernet header, such as an
    L2 tunnel, declares it with the :c:enumerator:`NET_L2_ETHERNET_FRAMES` L2 flag. The Ethernet
    conditions of the :ref:`packet filter <net_pkt_filter_interface>` read the header on such
    interfaces only.
  * HTTP server: accepted connections now have ``TCP_NODELAY`` set, so a response
    sent in several pieces (every TLS response, every websocket frame) is no
    longer held back by the client's delayed acknowledgements. Applications that
    prefer Nagle's algorithm can disable
    :kconfig:option:`CONFIG_HTTP_SERVER_TCP_NODELAY`.
  * HTTP server: HTTPS services no longer run the TLS handshake inside ``accept()``. A client that
    opens a connection and then stalls its handshake used to stop the whole server, HTTP services
    included, for up to :kconfig:option:`CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT` per connection.
  * HTTP server: a send to a client that does not take data now fails after
    :kconfig:option:`CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT`, and, with
    :kconfig:option:`CONFIG_NET_CONTEXT_LINGER`, the server resets the connection. On a TCP socket
    without TLS, this limit needs :kconfig:option:`CONFIG_NET_CONTEXT_SNDTIMEO`, and
    :kconfig:option:`CONFIG_NET_SOCKET_MAX_SEND_WAIT` also limits the send. HTTP/3 is not
    affected. Before, a TLS client that kept its receive window at zero held the server for as
    long as it wanted.
    :kconfig:option:`CONFIG_HTTP_SERVER` now implies :kconfig:option:`CONFIG_NET_CONTEXT_LINGER`,
    which adds a semaphore and the linger option to each network context and a delayed work item to
    each TCP connection.
  * HTTP server: the new :kconfig:option:`CONFIG_HTTP_SERVER_RESPONSE_SEND_TIMEOUT` limits the
    time that the server waits in send calls for the answer to one batch of received data. A client
    that takes a little data before each send timeout can keep the server thread, and thus all
    other clients, for the whole response. The default 0 gives no limit. Set a limit, for example
    30 seconds, for a server that untrusted clients can reach. The server then also drops a
    response that needs more time than the limit to go out on a slow link.
  * The :ref:`IEEE 1588 PTP stack <ptp_interface>` can join a domain selected at build time and
    filters received messages by domain number. PTP instances using different domain numbers can
    share a network.
  * The native network stack runs its protocol timers and deferred work on a dedicated work queue
    instead of the system work queue, so that a slow system work queue item no longer delays DHCP,
    Neighbor Discovery, address conflict detection or DNS timeouts, and the stack no longer holds
    up other system work queue users. See :kconfig:option:`CONFIG_NET_DEDICATED_WORKQUEUE` and the
    :ref:`migration guide <migration_4.6>`.
  * Network management event callbacks can run on the networking work queue instead of a thread of
    their own, :kconfig:option:`CONFIG_NET_MGMT_EVENT_NET_WORKQUEUE`, which saves that thread.
  * The connection manager tracks name resolution readiness, see
    :ref:`conn_mgr_monitoring_dns`: :c:macro:`NET_EVENT_L4_DNS_READY`,
    :c:macro:`NET_EVENT_L4_DNS_LOST` and :c:func:`conn_mgr_dns_is_ready`.
  * :c:func:`net_url_parse` splits a URL into its components without copying, with helpers
    to copy a component or the HTTP request target into a buffer and to compare the scheme.
    See :ref:`net_url_interface`.
  * :c:func:`net_sockaddr_copy` copies an IPv4 or IPv6 socket address into a
    :c:struct:`net_sockaddr_storage`, reading only as many bytes of the source as its
    family defines.
  * Threads can block until the network is ready with :c:func:`conn_mgr_wait_ready`,
    instead of tracking connection manager events, see :ref:`conn_mgr_monitoring_waiting`.
    With a ``last_seen`` value, it also paces retries after a failed connection attempt.
  * :c:func:`conn_mgr_get_ready_addr_family` gives the ``ai_family`` to pass to
    :c:func:`zsock_getaddrinfo` so that hostnames resolve only to addresses of a ready
    address family, see :ref:`conn_mgr_monitoring_addr_family`.
  * :c:func:`dns_resolve_get_server_families` reports the address families of the
    available unicast DNS servers.
  * :c:func:`zsock_getaddrinfo` orders ``AF_UNSPEC`` results as per a subset of
    :rfc:`6724`: reachable destinations first, then IPv6 before IPv4. Dual-stack
    applications that use the first result now connect over IPv6 when it is
    usable. :kconfig:option:`CONFIG_NET_SOCKETS_DNS_PREFER_IPV4` restores the
    preference of IPv4, see the :ref:`migration guide <migration_4.6>`.
  * The DHCPv4 client supports the IPv6-Only Preferred option (:rfc:`8925`), enabled with
    :kconfig:option:`CONFIG_NET_DHCPV4_OPTION_IPV6_ONLY_PREFERRED`. On an IPv6-mostly network
    the client then requests no IPv4 address for the time the server gives and raises
    :c:macro:`NET_EVENT_IPV4_DHCP_V6ONLY`. :c:func:`net_dhcpv4_set_ipv6_only_capable` selects
    the interfaces that can run without IPv4.
  * UDP sockets can send several datagrams with one call with the ``UDP_SEGMENT`` socket option
    or control message, as on Linux, when the experimental
    :kconfig:option:`CONFIG_NET_UDP_GSO` is enabled. The stack handles the call once and splits
    it into datagrams before they are queued for the network driver. A driver that can split
    such blocks itself declares it with :c:func:`net_if_set_gso_limits`. zperf sends several
    datagrams per call with the ``-g`` option of ``zperf udp upload``, see :ref:`zperf`.
  * Added the :ref:`STUN <stun_interface>` library, a codec for the messages of
    :rfc:`8489` with the attributes of ICE (:rfc:`8445`): parsing, building,
    MESSAGE-INTEGRITY, FINGERPRINT and the address attributes. A device finds out
    its public address with the Binding transaction, the blocking socket client
    or the ``net stun`` shell commands.
  * Added the :ref:`TURN <turn_interface>` client (:rfc:`8656`), which makes, refreshes
    and deletes an allocation of a relayed address on a TURN server over UDP, with the
    long-term credentials of :rfc:`8489`, and exchanges data with peers through that
    address in Send and Data indications. It does no I/O: the application owns the
    socket.

  * QUIC: an application can reset the sending part of a stream with an application error
    code, and read the code the peer reset a stream with, through the
    :c:enumerator:`ZSOCK_QUIC_SO_STREAM_RESET` and
    :c:enumerator:`ZSOCK_QUIC_SO_STREAM_PEER_RESET_CODE` socket options. An application
    protocol such as HTTP/3 ends a request or a response this way.

  * New :ref:`multiprotocol HTTP client <http_client_multiprotocol_interface>`
    (:kconfig:option:`CONFIG_HTTP_CLIENT_MULTIPROTOCOL`), a client API meant to
    cover HTTP/1.1, HTTP/2 and HTTP/3 over pluggable transports, with any number
    of requests per connection in a synchronous or an asynchronous mode. HTTP/2
    over TCP and TLS is supported in this release.

  * OCPP: the charge point can authenticate to the central system with HTTP Basic
    authentication (:kconfig:option:`CONFIG_OCPP_BASIC_AUTH`), with the credentials set in the
    new :c:struct:`ocpp_basic_auth` member of :c:struct:`ocpp_cs_info`. This is the charge
    point authentication of the security profiles 1 and 2 of the OCPP 1.6 security
    whitepaper. Their ``AuthorizationKey`` configuration key is not implemented, see
    :ref:`ocpp_basic_auth`.
  * mDNS: Reverse lookups are now answered.
  * mDNS: :c:func:`mdns_responder_foreach_ext_record` walks the records registered with
    :c:func:`mdns_responder_set_ext_records`, and the ``net dns list`` shell command lists them
    next to the static DNS-SD records.
  * CoAP server: a resource can require OSCORE on a service that also serves requests
    without it, with :c:member:`coap_resource.oscore_required`. A resource handler gets the
    OSCORE context of a protected request in :c:member:`coap_packet.oscore_ctx`. An OSCORE
    request without ``kid context`` is matched to a context that has an ID Context.
  * CoAP server: with :kconfig:option:`CONFIG_COAP_OSCORE`, a resource handler that returns
    ``-EACCES`` is now answered with 4.01 (Unauthorized). Such a request got no reply before.

  * Ethernet bridge

    * The bridge learns the port of each source MAC address into its FDB
      (:kconfig:option:`CONFIG_NET_ETHERNET_BRIDGE_FDB_LEARNING`), so that a frame to a known
      destination is sent out of one port instead of being flooded.
      Learned entries age out after
      :kconfig:option:`CONFIG_NET_ETHERNET_BRIDGE_FDB_AGEING_TIME` seconds without a frame from
      their address, and :c:struct:`eth_bridge_fdb_entry` records when that frame was last seen
      (FDB API version 0.2.0).
    * Experimental support for the Rapid Spanning Tree Protocol of IEEE Std 802.1Q-2014
      (:kconfig:option:`CONFIG_NET_ETHERNET_BRIDGE_STP`). Once started on a bridge with
      :c:func:`eth_bridge_stp_enable`, it blocks the bridge ports that would make a loop and
      falls back to STP BPDUs on a port where an STP bridge is attached. The
      ``NET_EVENT_ETHERNET_BRIDGE_PORT_STATE``, ``NET_EVENT_ETHERNET_BRIDGE_NEW_ROOT`` and
      ``NET_EVENT_ETHERNET_BRIDGE_TOPOLOGY_CHANGE`` net_mgmt events report port role and state
      changes, a new root bridge and the start of a topology change. The protocol does not
      run on ports that forward frames in hardware, DSA switch ports and Ethernet devices that
      report the new :c:enumerator:`ETHERNET_HW_PORT_FORWARDING` capability, as it cannot
      block them, unless the device also reports the new
      :c:enumerator:`ETHERNET_HW_STP_PORT_STATE` capability and takes the port state and FDB
      flushes from the protocol.

  * Packet filter

    * The ``local_in`` rules can match UDP and TCP packets by source or destination port with
      :c:macro:`NPF_UDP_SRC_PORT_MATCH`, :c:macro:`NPF_UDP_DST_PORT_MATCH`,
      :c:macro:`NPF_TCP_SRC_PORT_MATCH` and :c:macro:`NPF_TCP_DST_PORT_MATCH`, and TCP segments
      by the flags of their header with :c:macro:`NPF_TCP_FLAGS_MATCH`. A rule list can thus,
      for example, drop the TCP connection requests to all but some ports.
    * The ``local_in`` rules are now applied to received ICMPv4, ICMPv6 and IGMP packets as
      well, see the :ref:`migration guide <migration_4.6>`. They can match them with
      :c:macro:`NPF_ICMPV4_MATCH`, :c:macro:`NPF_ICMPV6_MATCH`,
      :c:macro:`NPF_ICMPV4_TYPE_MATCH`, :c:macro:`NPF_ICMPV6_TYPE_MATCH` and
      :c:macro:`NPF_IGMP_MATCH`, for example to drop echo requests or router advertisements on
      an interface.
    * The rules can tell the packets that the IP stack has reassembled from fragments from the
      other ones with the new conditions :c:macro:`NPF_IP_REASSEMBLED_MATCH` and
      :c:macro:`NPF_IP_REASSEMBLED_UNMATCH`.
    * The rules can tell the fragments of an IP packet from the other packets with the new
      conditions :c:macro:`NPF_IP_FRAGMENT_MATCH` and :c:macro:`NPF_IP_FRAGMENT_UNMATCH`, for
      example to drop them or to get each packet once, whether it was fragmented or not.
    * The rules of all rule lists can limit the rate of the packets they match with the new
      conditions :c:macro:`NPF_RATE_LIMIT` and :c:macro:`NPF_RATE_LIMIT_OVER`, for example to
      answer a limited number of ping requests per second only.

    See :ref:`net_pkt_filter_interface`.

  * The ICMP message types are now defined in the public
    :zephyr_file:`include/zephyr/net/icmp.h` header.

  * TCP can scale its window (RFC 7323) when :kconfig:option:`CONFIG_NET_TCP_WINDOW_SCALE` is
    enabled, so a connection can use send and receive windows above 64 KB. The window size
    options, ``SO_RCVBUF`` and ``SO_SNDBUF`` then accept values up to 65535 << 14.
  * TCP derives the retransmission timeout (RTO) of each connection from its measured round
    trip time (:rfc:`6298`). :kconfig:option:`CONFIG_NET_TCP_INIT_RETRANSMISSION_TIMEOUT` is
    only used until the first measurement, so a path slower than that value, for example with
    large windows or Wi-Fi power save, no longer causes spurious retransmissions of the whole
    window. The RTO is kept between :kconfig:option:`CONFIG_NET_TCP_MIN_RTO` and
    :kconfig:option:`CONFIG_NET_TCP_MAX_RTO`. The retransmissions, and so the time until an
    unanswered connection fails with ``-ETIMEDOUT``, grow with the RTO of the connection.
  * TCP data segments of one connection that arrive together can be merged into one packet
    before the IP layer when the experimental :kconfig:option:`CONFIG_NET_GRO` is enabled, so
    the IP and TCP input run once for them. Segments are merged only when they wait in an RX
    traffic class queue together, so a lightly loaded link is not delayed. Packet capture and
    packet sockets still see every frame.
  * TCP can send the payload of a segment from views into its send queue instead of copying it a
    second time, when :kconfig:option:`CONFIG_NET_TCP_TX_SEGMENT_VIEWS` is enabled. The option
    is disabled by default. Only interfaces whose driver allows it with
    :c:func:`net_if_set_tx_sg_frags` use views, at present NXP ENET and loopback. With the option
    enabled, network drivers and L2 code must not write into the payload of a packet they send,
    nor pad a frame by adding to the tailroom of its fragments.
  * TCP can send new data as a block of several segments in one packet when
    :kconfig:option:`CONFIG_NET_TCP_GSO` is enabled. The option is experimental and disabled by
    default. TCP and IP then run once per block, and the stack splits the block into segments
    before they are queued for the network driver, unless the interface takes TCP blocks itself,
    as it says with :c:func:`net_if_set_gso_limits`. A block holds at most
    :kconfig:option:`CONFIG_NET_TCP_GSO_MAX_SEGMENTS` segments when it is split in software.
    Only the last segment of a block carries PSH. Retransmissions are still sent one segment at
    a time.
  * TCP uses the SACK blocks of the peer when it retransmits (:rfc:`6675`): after a loss it
    resends only the data the peer reports missing, and repairs several losses in one window
    without waiting for the retransmission timer. :kconfig:option:`CONFIG_NET_TCP_SACK` now
    enables two sides, both on by default: :kconfig:option:`CONFIG_NET_TCP_SACK_RECV` reports
    received data out of order, and :kconfig:option:`CONFIG_NET_TCP_SACK_SEND` does the loss
    recovery. Without the receive queue (:kconfig:option:`CONFIG_NET_TCP_RECV_QUEUE_TIMEOUT`
    set to 0), SACK permitted is now offered for the sending side.

  * Wi-Fi

    * Added external PMKSA cache import and export support, controlled by
      :kconfig:option:`CONFIG_WIFI_MGMT_PMKSA_IMPORT` and
      :kconfig:option:`CONFIG_WIFI_MGMT_PMKSA_EXPORT`. New requests query and selectively flush
      the cache, and new events report added and removed entries. The hostap backend
      implements import, export, and selective flush. (:github:`115470`)
    * A connect request with a timeout no longer reports
      :c:enumerator:`WIFI_STATUS_CONN_AP_NOT_FOUND` for every connect scan that misses the AP.
      If the AP is still not found when the timeout expires, the request ends with
      :c:enumerator:`WIFI_STATUS_CONN_AP_NOT_FOUND` instead of
      :c:enumerator:`WIFI_STATUS_CONN_TIMEOUT`. The supplicant's own reconnect attempts no
      longer report AP not found after every scan. Connect requests without a timeout are not
      affected. (:github:`127474`)
    * Wi-Fi drivers, including out-of-tree drivers, can call
      :c:func:`wifi_mgmt_sta_roamed` to report a completed station roam. Applications
      can listen for :c:macro:`NET_EVENT_WIFI_STA_ROAMED` to obtain the new BSSID. The
      caller states whether the link stayed up during the roam, and only then is
      :c:macro:`NET_EVENT_IF_ATTACHMENT_CHANGED` requested as well. ESP32 reports completed
      roams to a different BSSID on the same SSID, including roams that take the interface
      down and back up.

    * Added an experimental native driver for the Infineon AIROC CYW43439 and CYW55500, enabled
      with :kconfig:option:`CONFIG_WIFI_AIROC_NATIVE`. It talks to the device over SDIO or gSPI
      itself instead of through the Wi-Fi Host Driver library, and is a station with open,
      WPA-PSK and WPA2-PSK security, and WPA3-SAE on CYW43439. Optionally, a WPA auto personal
      join scans for the network and uses the security it offers, and a connect request can
      name the access point and channel. The driver based on the library stays the default.

  * SNMP

    * New :ref:`SNMPv1 and SNMPv2c agent <snmp_interface>` (:kconfig:option:`CONFIG_SNMP`)
      with build-time registration of managed objects. It implements the MIB-2 system and snmp
      groups of :rfc:`3418`, the SNMP-MPD-MIB of :rfc:`3412` and, with
      :kconfig:option:`CONFIG_SNMP_FRAMEWORK_MIB`, the SNMP-FRAMEWORK-MIB of :rfc:`3411`.

* Profiling

  * Added a :ref:`performance event subsystem <profiling-perf>` with provider-based event
    discovery, standalone event counting sessions, supervisor-only C APIs, and optional
    ``perf list`` and ``perf stat`` shell commands.

  * Added :ref:`CPU performance event providers <profiling-perf-provider-cpu>` backed by
    portable PMU discovery, with Arm64 PMUv3 support. Applications can enumerate each CPU's
    supported events without disturbing measurements and collect grouped counters across CPUs.

* PTP Clock

  * :c:func:`ptp_clock_adjust_rate` adjusts the clock rate by an offset in scaled parts per
    million, as used by gPTP and IEEE 1588, instead of a floating-point ratio, so rate
    corrections no longer need floating-point arithmetic.

  * :ref:`MQTT 5.0 <mqtt_socket_interface>` support in the MQTT client
    (:kconfig:option:`CONFIG_MQTT_VERSION_5_0`) is no longer experimental.

* USB Type-C

  * Dual-role ports can prefer the Sink role through the Try.SNK and TryWait.SRC states
    (:kconfig:option:`CONFIG_USBC_CSM_DRP_TRY_SNK`).

* Utilities

  * :c:func:`utf8_is_valid` checks a given number of bytes for well-formed UTF-8
    as defined in :rfc:`3629`; overlong sequences, UTF-16 surrogates and code
    points above U+10FFFF are refused.

* Video

  * Controls can be buttons (:c:enumerator:`VIDEO_CTRL_TYPE_BUTTON`): command-like controls that
    hold no value, such as a reset or a one-shot capture trigger, for which the driver is called on
    each write. :c:macro:`VIDEO_CTRL_FLAG_EXECUTE_ON_WRITE` makes a control with a value, such as
    a relative pan or zoom step, call the driver on each write even when the value does not change.

* Shell

  * With :kconfig:option:`CONFIG_SHELL_WILDCARD` enabled, an argument containing ``*`` or ``?``
    that matches no subcommand is now passed to the command handler unchanged. Previously the
    command was run without that argument and its remaining arguments, which usually failed
    with a wrong argument count.

  * Added :c:func:`shell_wall_fprintf`, :c:func:`shell_wall_vfprintf`, :c:func:`shell_wall_hexdump`,
    the per-color :c:func:`shell_wall_fprintf_info`, :c:func:`shell_wall_fprintf_normal`,
    :c:func:`shell_wall_fprintf_warn` and :c:func:`shell_wall_fprintf_error`, and the
    :c:macro:`shell_wall_print`, :c:macro:`shell_wall_info`, :c:macro:`shell_wall_warn` and
    :c:macro:`shell_wall_error` macros, which print to all active shell instances. They are meant
    for output from callbacks, which have no shell instance at hand.

* zbus

  * Channel operations, observer notifications, subscriber wake-ups and async listener
    callbacks can be traced with :kconfig:option:`CONFIG_TRACING_ZBUS`, and the CTF backend
    records them, see :ref:`zbus_tracing`.

Devicetree
**********

* New ``var-uint64`` binding property type for variable-length unsigned integers of up to 64
  bits, encoded as one cell (32-bit) or two cells (64-bit, high word first) and read with a scalar
  ``DT_PROP`` macro.

* Counter alarm channels can be referenced from devicetree with a ``counter-alarms`` specifier, for
  counter nodes that set ``#counter-alarm-cells``. A consumer reads it into a
  :c:struct:`counter_alarm_dt_spec` with :c:macro:`COUNTER_ALARM_DT_SPEC_GET` and passes it to
  :c:func:`counter_set_channel_alarm_dt`, so that the channel assignment is made in the devicetree
  instead of in the driver.

* :dtcompatible:`gnss-nmea-generic` supports optional enable and reset GPIOs, with configurable
  reset pulse and wake-up delays.

* :dtcompatible:`zephyr,charger-gpio` supports charging and charge-complete status inputs,
  including chargers without a software-controlled enable pin.

* Networking

  * Added on-device generation of TLS private keys and Certificate Signing Requests (CSRs),
    so that the private key never leaves the device. See
    :c:func:`tls_credential_keygen_generate` and :c:func:`tls_credential_keygen_delete`.
    Enable it with :kconfig:option:`CONFIG_TLS_CREDENTIALS_KEYGEN`.
    The :ref:`TLS credentials shell <tls_credentials_shell>` has the new ``cred keygen``,
    ``cred keydel``, ``cred csr`` and ``cred pubkey`` commands, and the
    :zephyr:code-sample:`tls-keygen` sample shows the full flow.

* Infineon Serial Communication Block (SCB) nodes now name the SCB IP revision the part
  implements, ahead of the generic :dtcompatible:`infineon,scb` compatible, for example
  ``compatible = "infineon,mxscb-4.5", "infineon,scb";``. The new compatibles are
  :dtcompatible:`infineon,m0s8scb-2.0`, :dtcompatible:`infineon,mxscb-1.0`,
  :dtcompatible:`infineon,mxscb-2.0`, :dtcompatible:`infineon,mxscb-3.0`,
  :dtcompatible:`infineon,mxscb-4.0`, :dtcompatible:`infineon,mxscb-4.2`,
  :dtcompatible:`infineon,mxscb-4.4`, :dtcompatible:`infineon,mxscb-4.5` and
  :dtcompatible:`infineon,mxs22scb-1.0`. The register map differs between revisions, so a driver
  can match on these instead of inferring the revision from the SoC.

* ESP32 SDHC slots support GPIO-based card detection, including GPIOs on external expanders.
  Configure the optional ``cd-gpios`` property in :dtcompatible:`espressif,esp32-sdhc-slot`.
  An optional sleep pinctrl state controls the signal pins while card power is off.

* On NXP RW61x, the wakeup routes used by the PM, wireless and RD button
  samples can be configured through ``wakeup-ctrls`` using named wakeup
  source specifiers. Peripheral alarm, interrupt and pin configuration remain separate
  from wakeup routing.

Other notable changes
*********************

* Architectures

  * ARM Cortex-A/R: with :kconfig:option:`CONFIG_USE_SWITCH`, ISRs run in SYS mode and nested
    interrupts use the interrupt stack, which fixes return address corruption by a nested IRQ
    (:github:`122601`).

* Boards

  * :zephyr:board:`STM32L496G-DISCO <stm32l496g_disco>` supports the 1.54 inch 240x240 ST7789V TFT
    display, connected over the FMC parallel interface, and its capacitive touch panel. The display
    accepts RGB565 pixels only; other pixel formats are not supported on this interface yet.

* Bluetooth

  * :kconfig:option:`CONFIG_BT_PRIVACY` can now be enabled in Broadcaster- and Observer-only builds,
    without :kconfig:option:`CONFIG_BT_SMP`.

* Hardware information

  * NXP RW61x hwinfo reports PM4 wakeup resets as :c:macro:`RESET_LOW_POWER_WAKE`.

* I2S

  * New :c:macro:`I2S_FMT_DATA_FORMAT_PDM` data format for controllers that convert PCM samples
    to a pulse density modulated stream. :dtcompatible:`espressif,esp32-i2s` supports it for
    transmit on I2S0 of the SoCs with a PCM to PDM converter, except the ESP32.

* Interrupt controllers

  * GIC v3 LPI and ITS tables use bounded static storage, making their memory requirements
    predictable at build time and allowing initialization without a system heap. See the
    :ref:`migration guide <migration_4.6>` for capacity sizing and heap configuration changes.

* Kernel

  * Threads can be created pinned to CPU 0 by default instead of being allowed on all CPUs, with
    :kconfig:option:`CONFIG_SCHED_CPU_MASK_DEFAULT_SINGLE_CPU`. A thread's mask can be widened with
    :c:func:`k_thread_cpu_mask_enable` while it is not runnable (before it is started, or while
    it is blocked or suspended).
  * Added :kconfig:option:`CONFIG_TIMER_SINGLE_OWNER` (supported by
    :kconfig:option:`CONFIG_RISCV_MACHINE_TIMER`) to pin system timer interrupt handling to the boot
    CPU in SMP mode and avoid timeout blackouts when secondary CPUs mask local interrupts.

* Memory controllers

  * A PSRAM on the second chip select of the RP2350 QSPI memory interface can be used as
    memory-mapped RAM and as the external memory of the shared multi-heap, see
    :dtcompatible:`raspberrypi,rp2350-qmi-psram`. It stays accessible after flash writes.

* NXP

  * RW610 and RW612 SoC clock initialization now applies SVC voltage and
    voltage-sensor thresholds before raising the CPU clock, including PM3
    recovery. This applies to all RW6xx boards using the default clock
    initialization, including builds without system power management. See the
    :ref:`migration guide <migration_4.6>` for downstream voltage configuration.

* Raspberry Pi

  * RP2040 now supports 200 MHz system and peripheral clocks. The default remains 125 MHz.
    Use the :ref:`snippet-rp2040-200mhz` snippet to enable 200 MHz operation.

* Sensors

  * :dtcompatible:`bosch,bme680` also supports the BME688 and BME690, detected at runtime from
    the variant ID register, including the BME690 compensation and the high-range gas
    measurement of both parts.

* Twister

  * A test scenario can set ``platform_scope`` to name the platforms it is built on when twister
    selects the platforms, including with ``--all``. Unlike ``platform_allow``, it does not exclude
    the scenario from a platform requested on the command line. See :ref:`test_config_args`.

* West

  * ``west spdx`` honors the ``SOURCE_DATE_EPOCH`` environment variable, so that the same build
    gives the same SBOM. See :ref:`west-spdx-reproducible`.

..
  Any more descriptive subsystem or driver changes. Do you really want to write
  a paragraph or is it enough to link to the documentation of the change?
