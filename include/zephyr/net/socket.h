/**
 * @file
 * @brief BSD Sockets compatible API definitions
 *
 * An API for applications to use BSD Sockets like API.
 */

/*
 * Copyright (c) 2017-2018 Linaro Limited
 * Copyright (c) 2021 Nordic Semiconductor
 * Copyright (c) 2025 Aerlync Labs Inc.
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_NET_SOCKET_H_
#define ZEPHYR_INCLUDE_NET_SOCKET_H_

/**
 * @brief BSD Sockets compatible API
 * @defgroup bsd_sockets BSD Sockets compatible API
 * @since 1.9
 * @version 1.0.1
 * @ingroup networking
 * @{
 */

#include <zephyr/kernel.h>
#include <sys/types.h>
#include <zephyr/types.h>
#include <zephyr/device.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket_select.h>
#include <zephyr/net/socket_poll.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/net/dns_resolve.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @name Options for poll()
 * @{
 */
/* ZSOCK_POLL* values are compatible with Linux */
/** zsock_poll: Poll for readability */
#define ZSOCK_POLLIN 1
/** zsock_poll: Poll for exceptional condition */
#define ZSOCK_POLLPRI 2
/** zsock_poll: Poll for writability */
#define ZSOCK_POLLOUT 4
/** zsock_poll: Poll results in error condition (output value only) */
#define ZSOCK_POLLERR 8
/** zsock_poll: Poll detected closed connection (output value only) */
#define ZSOCK_POLLHUP 0x10
/** zsock_poll: Invalid socket (output value only) */
#define ZSOCK_POLLNVAL 0x20
/** @} */

/**
 * @name Options for sending and receiving data
 * @{
 */
/** zsock_recv: Read data without removing it from socket input queue */
#define ZSOCK_MSG_PEEK 0x02
/** zsock_recvmsg: Control data buffer too small.
 */
#define ZSOCK_MSG_CTRUNC 0x08
/** zsock_recv: return the real length of the datagram, even when it was longer
 *  than the passed buffer
 */
#define ZSOCK_MSG_TRUNC 0x20
/** zsock_recv/zsock_send: Override operation to non-blocking */
#define ZSOCK_MSG_DONTWAIT 0x40
/** zsock_recv: block until the full amount of data can be returned */
#define ZSOCK_MSG_WAITALL 0x100
/** zsock_recvmsg: Read a notification from the error queue of the socket
 *  instead of data. It never blocks. See ZSOCK_SO_ZEROCOPY.
 */
#define ZSOCK_MSG_ERRQUEUE 0x2000
/** zsock_send, zsock_sendto, zsock_sendmsg: Send from the buffer of the
 *  application without copying it, where the interface allows it, on a
 *  socket with ZSOCK_SO_ZEROCOPY set. The application must not change the
 *  buffer until the error queue reports the send complete. Ignored when the
 *  option is not set.
 */
#define ZSOCK_MSG_ZEROCOPY 0x4000000
/** @} */

/**
 * @name Socket error queue
 * @{
 */

/**
 * @brief Notification read from the error queue of a socket.
 *
 * The data of the ancillary message that zsock_recvmsg() returns with
 * ZSOCK_MSG_ERRQUEUE. It has the layout of struct sock_extended_err of Linux.
 * For a completion of zero-copy sends, ee_origin is
 * ZSOCK_SO_EE_ORIGIN_ZEROCOPY, ee_errno is 0, and the sends with the ids from
 * ee_info to ee_data, both included, are complete.
 */
struct net_sock_extended_err {
	uint32_t ee_errno; /**< Error number, 0 for a zero-copy completion */
	uint8_t ee_origin; /**< Where the notification comes from */
	uint8_t ee_type;   /**< Type, 0 for a zero-copy completion */
	uint8_t ee_code;   /**< Code, ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED or 0 */
	uint8_t ee_pad;    /**< Padding */
	uint32_t ee_info;  /**< First id of the completed zero-copy sends */
	uint32_t ee_data;  /**< Last id of the completed zero-copy sends */
};

/** Notification about zero-copy sends */
#define ZSOCK_SO_EE_ORIGIN_ZEROCOPY 5

/** The data of the completed sends was copied after all */
#define ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED 1

/** Address that follows a struct net_sock_extended_err in the ancillary
 *  message of an IPv4 or IPv6 socket. It is zero for a zero-copy completion.
 */
#define ZSOCK_SO_EE_OFFENDER(ee) ((struct net_sockaddr *)((ee) + 1))

/** @} */

/**
 * @name Options for shutdown() function
 * @{
 */
/* Well-known values, e.g. from Linux man 2 shutdown:
 * "The constants SHUT_RD, SHUT_WR, SHUT_RDWR have the value 0, 1, 2,
 * respectively". Some software uses numeric values.
 */
/** zsock_shutdown: Shut down for reading */
#define ZSOCK_SHUT_RD 0
/** zsock_shutdown: Shut down for writing */
#define ZSOCK_SHUT_WR 1
/** zsock_shutdown: Shut down for both reading and writing */
#define ZSOCK_SHUT_RDWR 2
/** @} */

/**
 * @defgroup secure_sockets_options Socket options for TLS
 * @since 1.13
 * @version 0.8.0
 * @{
 */
/**
 * @name Socket options for TLS
 * @{
 */

/** Protocol level for TLS.
 *  Here, the same socket protocol level for TLS as in Linux was used.
 */
#define ZSOCK_SOL_TLS 282

/** Socket option to select TLS credentials to use. It accepts and returns an
 *  array of sec_tag_t that indicate which TLS credentials should be used with
 *  specific socket.
 */
#define ZSOCK_TLS_SEC_TAG_LIST 1
/** Write-only socket option to set hostname. It accepts a string containing
 *  the hostname (may be NULL to disable hostname verification). By default,
 *  hostname check is enforced for TLS clients.
 */
#define ZSOCK_TLS_HOSTNAME 2
/** Socket option to select ciphersuites to use. It accepts and returns an array
 *  of integers with IANA assigned ciphersuite identifiers.
 *  If not set, socket will allow all ciphersuites available in the system
 *  (Mbed TLS default behavior).
 */
#define ZSOCK_TLS_CIPHERSUITE_LIST 3
/** Read-only socket option to read a ciphersuite chosen during TLS handshake.
 *  It returns an integer containing an IANA assigned ciphersuite identifier
 *  of chosen ciphersuite.
 */
#define ZSOCK_TLS_CIPHERSUITE_USED 4
/** Write-only socket option to set peer verification level for TLS connection.
 *  This option accepts an integer with a peer verification level, compatible
 *  with Mbed TLS values:
 *    - 0 - none
 *    - 1 - optional
 *    - 2 - required
 *
 *  If not set, socket will use Mbed TLS defaults (none for servers, required
 *  for clients).
 */
#define ZSOCK_TLS_PEER_VERIFY 5
/** Write-only socket option to set role for DTLS connection. This option
 *  is irrelevant for TLS connections, as for them role is selected based on
 *  connect()/listen() usage. By default, DTLS will assume client role.
 *  This option accepts an integer with a TLS role, compatible with
 *  Mbed TLS values:
 *    - 0 - client
 *    - 1 - server
 */
#define ZSOCK_TLS_DTLS_ROLE 6
/** Socket option for setting the supported Application Layer Protocols.
 *  It accepts and returns a const char array of NULL terminated strings
 *  representing the supported application layer protocols listed during
 *  the TLS handshake.
 */
#define ZSOCK_TLS_ALPN_LIST 7
/** Socket option to set DTLS min handshake timeout. The timeout starts at min,
 *  and upon retransmission the timeout is doubled util max is reached.
 *  Min and max arguments are separate options. The time unit is ms.
 */
#define ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MIN 8

/** Socket option to set DTLS max handshake timeout. The timeout starts at min,
 *  and upon retransmission the timeout is doubled util max is reached.
 *  Min and max arguments are separate options. The time unit is ms.
 */
#define ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MAX 9

/** Socket option for preventing certificates from being copied to the Mbed TLS
 *  heap if possible. The option is only effective for DER certificates and is
 *  ignored for PEM certificates.
 */
#define ZSOCK_TLS_CERT_NOCOPY	       10
/** TLS socket option to use with offloading. The option instructs the network
 *  stack only to offload underlying TCP/UDP communication. The TLS/DTLS
 *  operation is handled by a native TLS/DTLS socket implementation from Zephyr.
 *
 *  Note, that this option is only applicable if socket dispatcher is used
 *  (CONFIG_NET_SOCKETS_OFFLOAD_DISPATCHER is enabled).
 *  In such case, it should be the first socket option set on a newly created
 *  socket. After that, the application may use SO_BINDTODEVICE to choose the
 *  dedicated network interface for the underlying TCP/UDP socket.
 */
#define ZSOCK_TLS_NATIVE 11
/** Socket option to control TLS session caching on a socket. Accepted values:
 *  - 0 - Disabled.
 *  - 1 - Enabled.
 *
 *  For TLS 1.3, sessions are cached when a NewSessionTicket message is
 *  received, which happens after the handshake completes. The application
 *  needs to receive from or poll the socket for the ticket to be processed
 *  and cached. The latest received ticket replaces the cache entry for the
 *  peer.
 */
#define ZSOCK_TLS_SESSION_CACHE 12
/** Write-only socket option to purge session cache immediately.
 *  This option accepts any value.
 */
#define ZSOCK_TLS_SESSION_CACHE_PURGE 13
/** Write-only socket option to control DTLS CID.
 *  The option accepts an integer, indicating the setting.
 *  Accepted values for the option are: 0, 1 and 2.
 *  Effective when set before connecting to the socket.
 *  - 0 - DTLS CID will be disabled.
 *  - 1 - DTLS CID will be enabled, and a 0 length CID value to be sent to the
 *        peer.
 *  - 2 - DTLS CID will be enabled, and the most recent value set with
 *        TLS_DTLS_CID_VALUE will be sent to the peer. Otherwise, a random value
 *        will be used.
 */
#define ZSOCK_TLS_DTLS_CID 14
/** Read-only socket option to get DTLS CID status.
 *  The option accepts a pointer to an integer, indicating the setting upon
 *  return.
 *  Returned values for the option are:
 *  - 0 - DTLS CID is disabled.
 *  - 1 - DTLS CID is received on the downlink.
 *  - 2 - DTLS CID is sent to the uplink.
 *  - 3 - DTLS CID is used in both directions.
 */
#define ZSOCK_TLS_DTLS_CID_STATUS 15
/** Socket option to set or get the value of the DTLS connection ID to be
 *  used for the DTLS session.
 *  The option accepts a byte array, holding the CID value.
 */
#define ZSOCK_TLS_DTLS_CID_VALUE 16
/** Read-only socket option to get the value of the DTLS connection ID
 *  received from the peer.
 *  The option accepts a pointer to a byte array, holding the CID value upon
 *  return. The optlen returned will be 0 if the peer did not provide a
 *  connection ID, otherwise will contain the length of the CID value.
 */
#define ZSOCK_TLS_DTLS_PEER_CID_VALUE 17
/** Socket option to configure DTLS socket behavior on connect().
 *  If set, DTLS connect() will execute the handshake with the configured peer.
 *  This is the default behavior.
 *  Otherwise, DTLS connect() will only configure peer address (as with regular
 *  UDP socket) and will not attempt to execute DTLS handshake. The handshake
 *  will take place in consecutive send()/recv() call.
 */
#define ZSOCK_TLS_DTLS_HANDSHAKE_ON_CONNECT 18
/** Read-only socket option to obtain the result of the certificate verification
 *  from the most recent handshake if TLS_PEER_VERIFY_OPTIONAL was set on the
 *  socket.
 *  The option accepts a pointer to a 32-bit unsigned integer, holding the
 *  verification result on return. A result of 0 indicates that verification
 *  was successful, otherwise the verification result is indicated by a set of
 *  flags. For mbed TLS backend, the flags are defined in "X509 Verify codes"
 *  section of x509.h header.
 */
#define ZSOCK_TLS_CERT_VERIFY_RESULT 19
/** Write-only socket option to configure a certificate verification callback for
 *  the socket. The option accepts a pointer to a @ref zsock_tls_cert_verify_cb
 *  structure, which contains pointers to the actual callback function and
 *  application-defined context.
 *
 *  If set, the certificate verification is delegated to the registered callback.
 *  In such case it's the application's responsibility to verify the provided
 *  certificates and decide whether to proceed or abort the handshake.
 *
 *  For TLS clients, hostname verification still applies. If no hostname is
 *  configured with @ref ZSOCK_TLS_HOSTNAME and peer verification is required,
 *  the handshake fails before the callback is invoked. Applications that
 *  verify the server identity in the callback should set
 *  @ref ZSOCK_TLS_HOSTNAME to NULL.
 *
 *  The option is only available if CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK
 *  Kconfig option is enabled.
 */
#define ZSOCK_TLS_CERT_VERIFY_CALLBACK 20
/** Write-only socket option to configure per-socket Max Fragment Length (MFL)
 *  for TLS 1.2. When set, overrides the global MFL derived from compile-time
 *  buffer sizes for this socket only. Accepts a pointer to an int holding one
 *  of the ZSOCK_TLS_MFL_* values.
 *
 *  By default (option not set) the socket advertises an MFL derived from
 *  CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN / CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN.
 *  Pass ZSOCK_TLS_MFL_DEFAULT to revert a socket back to this default after
 *  a previous call has overridden it.
 *
 *  Requires CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH.
 */
#define ZSOCK_TLS_MAX_FRAGMENT_LENGTH 21
/** Socket option to configure TLS server socket behavior on accept().
 *  Set on a listening TLS socket, inherited by the sockets accept() returns.
 *  Accepts a pointer to an int, 1 or 0.
 *  If set, accept() executes the whole TLS handshake with the new client before
 *  it returns, and reports a failed handshake as an error of accept() itself.
 *  This is the default behavior.
 *  Otherwise, accept() returns the new socket right after the TCP connection is
 *  accepted, and the handshake advances in consecutive recv(), send() and
 *  poll() calls on that socket. A non-blocking recv() or send() fails with
 *  EAGAIN while the handshake is in progress, a blocking one waits for it.
 *  poll() reports POLLIN only once the handshake has completed and application
 *  data is available, and POLLOUT only once the handshake has completed.
 *  A handshake that fails, or does not complete within
 *  CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT of accept(), puts the socket in error
 *  state: recv() and send() fail with ECONNABORTED or ETIMEDOUT and poll()
 *  reports POLLERR. The timeout is checked whenever the socket is used, so an
 *  application that polls the socket without a timeout should keep its own
 *  timer. Socket options describing the session, such as
 *  TLS_CIPHERSUITE_USED or TLS_CERT_VERIFY_RESULT, are valid only once the
 *  handshake has completed.
 *  Clearing it lets a server serve other clients while one client is slow to
 *  complete its handshake.
 */
#define ZSOCK_TLS_HANDSHAKE_ON_ACCEPT 22
/** Write-only socket option to configure a trusted CA callback for the socket.
 *  The option accepts a pointer to a @ref zsock_tls_trusted_ca_cb structure,
 *  which contains pointers to the actual callback function and
 *  application-defined context.
 *
 *  If set, the TLS backend asks the callback for the certificates that may
 *  have signed a certificate of the peer, and verifies the peer against them.
 *  The CA certificates of the security tags set with
 *  @ref ZSOCK_TLS_SEC_TAG_LIST are not used and not parsed for the socket, so
 *  a large set of CA certificates does not take memory in every socket.
 *  A server that asks for a client certificate sends an empty list of CA
 *  names in its request.
 *
 *  The option is only available if CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK
 *  Kconfig option is enabled.
 */
#define ZSOCK_TLS_TRUSTED_CA_CALLBACK 23

/* Valid values for @ref ZSOCK_TLS_MAX_FRAGMENT_LENGTH option */
#define ZSOCK_TLS_MFL_DEFAULT -1 /**< Use the global Kconfig-derived MFL. */
#define ZSOCK_TLS_MFL_DISABLED 0 /**< Do not send the MFL extension. */
#define ZSOCK_TLS_MFL_512 1      /**< Advertise 512-byte max fragment. */
#define ZSOCK_TLS_MFL_1024 2     /**< Advertise 1024-byte max fragment. */
#define ZSOCK_TLS_MFL_2048 3     /**< Advertise 2048-byte max fragment. */
#define ZSOCK_TLS_MFL_4096 4     /**< Advertise 4096-byte max fragment. */

/* Valid values for @ref TLS_PEER_VERIFY option */
#define ZSOCK_TLS_PEER_VERIFY_NONE 0     /**< Peer verification disabled. */
#define ZSOCK_TLS_PEER_VERIFY_OPTIONAL 1 /**< Peer verification optional. */
#define ZSOCK_TLS_PEER_VERIFY_REQUIRED 2 /**< Peer verification required. */

/* Valid values for @ref TLS_DTLS_ROLE option */
#define ZSOCK_TLS_DTLS_ROLE_CLIENT 0 /**< Client role in a DTLS session. */
#define ZSOCK_TLS_DTLS_ROLE_SERVER 1 /**< Server role in a DTLS session. */

/* Valid values for @ref TLS_CERT_NOCOPY option */
#define ZSOCK_TLS_CERT_NOCOPY_NONE 0     /**< Cert duplicated in heap */
#define ZSOCK_TLS_CERT_NOCOPY_OPTIONAL 1 /**< Cert not copied in heap if DER */

/* Valid values for @ref TLS_SESSION_CACHE option */
#define ZSOCK_TLS_SESSION_CACHE_DISABLED 0 /**< Disable TLS session caching. */
#define ZSOCK_TLS_SESSION_CACHE_ENABLED 1 /**< Enable TLS session caching. */

/* Valid values for @ref TLS_DTLS_CID (Connection ID) option */
#define ZSOCK_TLS_DTLS_CID_DISABLED		0 /**< CID is disabled  */
#define ZSOCK_TLS_DTLS_CID_SUPPORTED		1 /**< CID is supported */
#define ZSOCK_TLS_DTLS_CID_ENABLED		2 /**< CID is enabled   */

/* Valid values for @ref TLS_DTLS_CID_STATUS option */
#define ZSOCK_TLS_DTLS_CID_STATUS_DISABLED	0 /**< CID is disabled */
#define ZSOCK_TLS_DTLS_CID_STATUS_DOWNLINK	1 /**< CID is in use by us */
#define ZSOCK_TLS_DTLS_CID_STATUS_UPLINK	2 /**< CID is in use by peer */
#define ZSOCK_TLS_DTLS_CID_STATUS_BIDIRECTIONAL	3 /**< CID is in use by us and peer */

/** Data structure for @ref ZSOCK_TLS_TRUSTED_CA_CALLBACK socket option. */
struct zsock_tls_trusted_ca_cb {
	/** A pointer to the trusted CA callback function.
	 *
	 *  The actual callback function type is defined by Mbed TLS, see
	 *  documentation of mbedtls_x509_crt_ca_cb_t. The callback must return
	 *  a newly allocated list of certificates (mbedtls_calloc()), which the
	 *  TLS backend frees after use, so it cannot return a shared chain.
	 */
	void *cb;

	/** A pointer to an opaque context passed to the callback. */
	void *ctx;
};

/** Data structure for @ref ZSOCK_TLS_CERT_VERIFY_CALLBACK socket option. */
struct zsock_tls_cert_verify_cb {
	/** A pointer to the certificate verification callback function.
	 *
	 *  The actual callback function type is defined by mbed TLS, see
	 *  documentation of mbedtls_x509_crt_verify() function.
	 */
	void *cb;

	/** A pointer to an opaque context passed to the callback. */
	void *ctx;
};
/** @} */ /* for @name */
/** @} */ /* for @defgroup */

/**
 * @brief Definition used when querying address information.
 *
 * A linked list of these descriptors is returned by getaddrinfo(). The struct
 * is also passed as hints when calling the getaddrinfo() function.
 */
struct zsock_addrinfo {
	struct zsock_addrinfo *ai_next; /**< Pointer to next address entry */
	int ai_flags;             /**< Additional options */
	int ai_family;            /**< Address family of the returned addresses */
	int ai_socktype;          /**< Socket type, for example NET_SOCK_STREAM or NET_SOCK_DGRAM */
	int ai_protocol;          /**< Protocol for addresses, 0 means any protocol */
	int ai_eflags;            /**< Extended flags for special usage */
	net_socklen_t ai_addrlen; /**< Length of the socket address */
	struct net_sockaddr *ai_addr; /**< Pointer to the address */
	char *ai_canonname;       /**< Optional official name of the host */

/** @cond INTERNAL_HIDDEN */
	struct net_sockaddr_storage _ai_addr;
	char _ai_canonname[DNS_MAX_NAME_SIZE + 1];
/** @endcond */
};

/**
 * @brief Obtain a file descriptor's associated net context
 *
 * With CONFIG_USERSPACE enabled, the kernel's object permission system
 * must apply to socket file descriptors. When a socket is opened, by default
 * only the caller has permission, access by other threads will fail unless
 * they have been specifically granted permission.
 *
 * This is achieved by tagging data structure definitions that implement the
 * underlying object associated with a network socket file descriptor with
 * `__net_socket`. All pointers to instances of these will be known to the
 * kernel as kernel objects with type K_OBJ_NET_SOCKET.
 *
 * This API is intended for threads that need to grant access to the object
 * associated with a particular file descriptor to another thread. The
 * returned pointer represents the underlying K_OBJ_NET_SOCKET  and
 * may be passed to APIs like k_object_access_grant().
 *
 * In a system like Linux which has the notion of threads running in processes
 * in a shared virtual address space, this sort of management is unnecessary as
 * the scope of file descriptors is implemented at the process level.
 *
 * However in Zephyr the file descriptor scope is global, and MPU-based systems
 * are not able to implement a process-like model due to the lack of memory
 * virtualization hardware. They use discrete object permissions and memory
 * domains instead to define thread access scope.
 *
 * User threads will have no direct access to the returned object
 * and will fault if they try to access its memory; the pointer can only be
 * used to make permission assignment calls, which follow exactly the rules
 * for other kernel objects like device drivers and IPC.
 *
 * @param sock file descriptor
 * @return pointer to associated network socket object, or NULL if the
 *         file descriptor wasn't valid or the caller had no access permission
 */
__syscall void *zsock_get_context_object(int sock);

/** @cond INTERNAL_HIDDEN */

/* Offloaded sockets bind their local port in the offload engine, outside the
 * net_context list, so net_context_port_in_use() cannot see them. The socket
 * layer tracks those bindings and answers this query for them.
 */
#if defined(CONFIG_NET_SOCKETS_OFFLOAD_PORT_TRACKING)
bool net_socket_offloaded_port_in_use(enum net_ip_protocol ip_proto, uint16_t local_port,
				      const struct net_sockaddr *local_addr);
#else
static inline bool net_socket_offloaded_port_in_use(enum net_ip_protocol ip_proto,
						    uint16_t local_port,
						    const struct net_sockaddr *local_addr)
{
	ARG_UNUSED(ip_proto);
	ARG_UNUSED(local_port);
	ARG_UNUSED(local_addr);

	return false;
}
#endif /* CONFIG_NET_SOCKETS_OFFLOAD_PORT_TRACKING */

/* Port-in-use check across both socket backends: native sockets tracked by
 * net_context and offloaded sockets tracked by the socket layer.
 */
bool net_socket_port_in_use(enum net_ip_protocol ip_proto, uint16_t local_port,
			    const struct net_sockaddr *local_addr);

/** @endcond */

/**
 * @brief Create a network socket
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/socket.html
 * for normative description.
 * This function is also exposed as `socket()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 *
 * If CONFIG_USERSPACE is enabled, the caller will be granted access to the
 * context object associated with the returned file descriptor.
 * @see zsock_get_context_object()
 *
 */
__syscall int zsock_socket(int family, int type, int proto);

/**
 * @brief Create an unnamed pair of connected sockets
 *
 * @details
 * See POSIX.1-2017 article
 * https://pubs.opengroup.org/onlinepubs/009695399/functions/socketpair.html
 * for normative description.
 * This function is also exposed as `socketpair()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_socketpair(int family, int type, int proto, int *sv);

/**
 * @brief Close a network socket
 *
 * @details
 * Close a network socket.
 * This function is also exposed as `close()`
 * if @kconfig{CONFIG_POSIX_API} is defined (in which case it
 * may conflict with generic POSIX `close()` function).
 */
__syscall int zsock_close(int sock);

/**
 * @brief Shutdown socket send/receive operations
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/shutdown.html
 * for normative description.
 * Native sockets support only `ZSOCK_SHUT_RD`: with `ZSOCK_SHUT_WR` or
 * `ZSOCK_SHUT_RDWR` the call fails with `ENOTSUP`.
 * This function is also exposed as `shutdown()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_shutdown(int sock, int how);

/**
 * @brief Bind a socket to a local network address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/bind.html
 * for normative description.
 * This function is also exposed as `bind()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_bind(int sock, const struct net_sockaddr *addr,
			 net_socklen_t addrlen);

/**
 * @brief Connect a socket to a peer network address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/connect.html
 * for normative description.
 * This function is also exposed as `connect()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_connect(int sock, const struct net_sockaddr *addr,
			    net_socklen_t addrlen);

/**
 * @brief Set up a STREAM socket to accept peer connections
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/listen.html
 * for normative description.
 * This function is also exposed as `listen()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_listen(int sock, int backlog);

/**
 * @brief Accept a connection on listening socket
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/accept.html
 * for normative description.
 * This function is also exposed as `accept()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_accept(int sock, struct net_sockaddr *addr, net_socklen_t *addrlen);

/**
 * @brief Send data to an arbitrary network address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/sendto.html
 * for normative description.
 * This function is also exposed as `sendto()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall ssize_t zsock_sendto(int sock, const void *buf, size_t len,
			       int flags, const struct net_sockaddr *dest_addr,
			       net_socklen_t addrlen);

/**
 * @brief Send data to a connected peer
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/send.html
 * for normative description.
 * This function is also exposed as `send()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
static inline ssize_t zsock_send(int sock, const void *buf, size_t len,
				 int flags)
{
	return zsock_sendto(sock, buf, len, flags, NULL, 0);
}

/**
 * @brief Send data to an arbitrary network address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/sendmsg.html
 * for normative description.
 * This function is also exposed as `sendmsg()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall ssize_t zsock_sendmsg(int sock, const struct net_msghdr *msg,
				int flags);

/**
 * @brief Receive data from an arbitrary network address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/recvfrom.html
 * for normative description.
 * This function is also exposed as `recvfrom()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall ssize_t zsock_recvfrom(int sock, void *buf, size_t max_len,
				 int flags, struct net_sockaddr *src_addr,
				 net_socklen_t *addrlen);

/**
 * @brief Receive a message from an arbitrary network address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/recvmsg.html
 * for normative description.
 * This function is also exposed as `recvmsg()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall ssize_t zsock_recvmsg(int sock, struct net_msghdr *msg, int flags);

/**
 * @brief Receive data from a connected peer
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/recv.html
 * for normative description.
 * This function is also exposed as `recv()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
static inline ssize_t zsock_recv(int sock, void *buf, size_t max_len,
				 int flags)
{
	return zsock_recvfrom(sock, buf, max_len, flags, NULL, NULL);
}

/**
 * @brief Control blocking/non-blocking mode of a socket
 *
 * @details
 * This functions allow to (only) configure a socket for blocking or
 * non-blocking operation (O_NONBLOCK).
 * This function is also exposed as `fcntl()`
 * if @kconfig{CONFIG_POSIX_API} is defined (in which case
 * it may conflict with generic POSIX `fcntl()` function).
 */
__syscall int zsock_fcntl_impl(int sock, int cmd, int flags);

/** @cond INTERNAL_HIDDEN */

/*
 * Need this wrapper because newer GCC versions got too smart and "typecheck"
 * even macros.
 */
static inline int zsock_fcntl_wrapper(int sock, int cmd, ...)
{
	va_list args;
	int flags;

	va_start(args, cmd);
	flags = va_arg(args, int);
	va_end(args);
	return zsock_fcntl_impl(sock, cmd, flags);
}

#define zsock_fcntl zsock_fcntl_wrapper

/** @endcond */

/**
 * @brief Control underlying socket parameters
 *
 * @details
 * See POSIX.1-2017 article
 * https://pubs.opengroup.org/onlinepubs/9699919799/functions/ioctl.html
 * for normative description.
 * This function enables querying or manipulating underlying socket parameters.
 * Currently supported @p request values include:
 *   - @ref ZFD_IOCTL_FIONBIO
 *   - @ref ZFD_IOCTL_FIONREAD
 *   - @ref ZFD_IOCTL_FIONWRITE
 * This function is also exposed as `ioctl()`
 * if @kconfig{CONFIG_POSIX_API} is defined (in which case
 * it may conflict with generic POSIX `ioctl()` function).
 *
 * @p arg is the single argument of @p request. Call it through
 * zsock_ioctl(), which takes the argument from its variable arguments.
 */
__syscall int zsock_ioctl_impl(int sock, unsigned long request, void *arg);

/** @cond INTERNAL_HIDDEN */

static inline int zsock_ioctl_wrapper(int sock, unsigned long request, ...)
{
	va_list args;
	void *arg;

	va_start(args, request);
	arg = va_arg(args, void *);
	va_end(args);

	return zsock_ioctl_impl(sock, request, arg);
}

#define zsock_ioctl zsock_ioctl_wrapper

/** @endcond */

/**
 * @brief Efficiently poll multiple sockets for events
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/poll.html
 * for normative description.
 * This function is also exposed as `poll()`
 * if @kconfig{CONFIG_POSIX_API} is defined (in which case
 * it may conflict with generic POSIX `poll()` function).
 */
static inline int zsock_poll(struct zsock_pollfd *fds, int nfds, int timeout)
{
	return zvfs_poll(fds, nfds, timeout);
}

/**
 * @brief Get various socket options
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/getsockopt.html
 * for normative description. In Zephyr this function supports a subset of
 * socket options described by POSIX, but also some additional options
 * available in Linux (some options are dummy and provided to ease porting
 * of existing code).
 * This function is also exposed as `getsockopt()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_getsockopt(int sock, int level, int optname,
			       void *optval, net_socklen_t *optlen);

/**
 * @brief Set various socket options
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/setsockopt.html
 * for normative description. In Zephyr this function supports a subset of
 * socket options described by POSIX, but also some additional options
 * available in Linux (some options are dummy and provided to ease porting
 * of existing code).
 * This function is also exposed as `setsockopt()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_setsockopt(int sock, int level, int optname,
			       const void *optval, net_socklen_t optlen);

/**
 * @brief Get peer name
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/getpeername.html
 * for normative description.
 * This function is also exposed as `getpeername()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_getpeername(int sock, struct net_sockaddr *addr,
				net_socklen_t *addrlen);

/**
 * @brief Get socket name
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/getsockname.html
 * for normative description.
 * This function is also exposed as `getsockname()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_getsockname(int sock, struct net_sockaddr *addr,
				net_socklen_t *addrlen);

/**
 * @brief Get local host name
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/gethostname.html
 * for normative description.
 * This function is also exposed as `gethostname()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_gethostname(char *buf, size_t len);

/**
 * @brief Convert network address from internal to numeric ASCII form
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/inet_ntop.html
 * for normative description.
 * This function is also exposed as `inet_ntop()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
static inline char *zsock_inet_ntop(net_sa_family_t family, const void *src,
				    char *dst, size_t size)
{
	return net_addr_ntop(family, src, dst, size);
}

/**
 * @brief Convert network address from numeric ASCII form to internal representation
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/inet_pton.html
 * for normative description.
 * This function is also exposed as `inet_pton()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
__syscall int zsock_inet_pton(net_sa_family_t family, const char *src, void *dst);

/** @cond INTERNAL_HIDDEN */
__syscall int z_zsock_getaddrinfo_internal(const char *host,
					   const char *service,
					   const struct zsock_addrinfo *hints,
					   struct zsock_addrinfo *res);
/** @endcond */

/* Flags for getaddrinfo() hints. */

/**
 * @name Flags for getaddrinfo() hints
 * @{
 */
/** Address for bind() (vs for connect()) */
#define ZSOCK_AI_PASSIVE 0x1
/** Fill in ai_canonname */
#define ZSOCK_AI_CANONNAME 0x2
/** Assume host address is in numeric notation, don't DNS lookup */
#define ZSOCK_AI_NUMERICHOST 0x4
/** May return IPv4 mapped address for IPv6  */
#define ZSOCK_AI_V4MAPPED 0x8
/** May return both native IPv6 and mapped IPv4 address for IPv6 */
#define ZSOCK_AI_ALL 0x10
/** IPv4/IPv6 support depends on local system config */
#define ZSOCK_AI_ADDRCONFIG 0x20
/** Assume service (port) is numeric */
#define ZSOCK_AI_NUMERICSERV 0x400
/** Extra flags present (see @rfc{5014}) */
#define ZSOCK_AI_EXTFLAGS 0x800
/** @} */

/**
 * @brief Resolve a domain name to one or more network addresses
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/getaddrinfo.html
 * for normative description.
 * This function is also exposed as `getaddrinfo()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
int zsock_getaddrinfo(const char *host, const char *service,
		      const struct zsock_addrinfo *hints,
		      struct zsock_addrinfo **res);

/**
 * @brief Free results returned by zsock_getaddrinfo()
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/freeaddrinfo.html
 * for normative description.
 * This function is also exposed as `freeaddrinfo()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
void zsock_freeaddrinfo(struct zsock_addrinfo *ai);

/**
 * @brief Convert zsock_getaddrinfo() error code to textual message
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/gai_strerror.html
 * for normative description.
 * This function is also exposed as `gai_strerror()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
const char *zsock_gai_strerror(int errcode);

/**
 * @name Flags for getnameinfo()
 * @{
 */
/** zsock_getnameinfo(): Resolve to numeric address. */
#define ZSOCK_NI_NUMERICHOST 1
/** zsock_getnameinfo(): Resolve to numeric port number. */
#define ZSOCK_NI_NUMERICSERV 2
/** zsock_getnameinfo(): Return only hostname instead of FQDN */
#define ZSOCK_NI_NOFQDN 4
/** zsock_getnameinfo(): Dummy option for compatibility */
#define ZSOCK_NI_NAMEREQD 8
/** zsock_getnameinfo(): Dummy option for compatibility */
#define ZSOCK_NI_DGRAM 16

/* POSIX extensions */

/** zsock_getnameinfo(): Max supported hostname length */
#ifndef ZSOCK_NI_MAXHOST
#define ZSOCK_NI_MAXHOST 64
#endif
/** @} */

/**
 * @brief Resolve a network address to a domain name or ASCII address
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/getnameinfo.html
 * for normative description.
 * This function is also exposed as `getnameinfo()`
 * if @kconfig{CONFIG_POSIX_API} is defined.
 */
int zsock_getnameinfo(const struct net_sockaddr *addr, net_socklen_t addrlen,
		      char *host, net_socklen_t hostlen,
		      char *serv, net_socklen_t servlen, int flags);

/**
 * @brief Send data to an arbitrary network address. The function will try
 *        to send all the data requested, blocking if necessary. User can set
 *        a limit on the time spent in the function using socket send timeout.
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/sendto.html
 * for normative description of the parameters. The function differs from
 * zsock_send() by trying to send all the data requested, blocking
 * if necessary until all data is sent or timeout occurs.
 * Note that this is only applicable for stream sockets like TCP.
 * If the timeout is set to K_NO_WAIT, the function will return after
 * the first send attempt, possibly sending less data than requested.
 *
 * @param sock Socket file descriptor
 * @param buf Pointer to data buffer to send
 * @param len Length of data to send
 * @param flags Socket flags for sending data
 * @param timeout Maximum time to wait until data is sent
 * @param sent_len Pointer to variable where to store the actual number of bytes
 *        sent. Can be set to NULL if the caller does not need this information.
 * @return 0 on success, -errno on failure
 */
int zsock_send_all(int sock, const void *buf, size_t len, int flags,
		   k_timeout_t timeout, size_t *sent_len);

/**
 * @brief Send data to an arbitrary network address. The function will try
 *       to send all the data requested, blocking if necessary. User can set
 *       a limit on the time spent in the function using socket send timeout.
 *
 * @details
 * See POSIX.1-2017 article
 * http://pubs.opengroup.org/onlinepubs/9699919799/functions/sendmsg.html
 * for normative description of the parameters. The function differs from
 * zsock_sendmsg() by trying to send all the data requested, blocking
 * if necessary until all data is sent or timeout occurs.
 * Note that this is only applicable for stream sockets like TCP.
 * If the timeout is set to K_NO_WAIT, the function will return after
 * the first send attempt, possibly sending less data than requested.
 *
 * @param sock Socket file descriptor
 * @param msg Pointer to message header describing data to send
 * @param flags Socket flags for sending data
 * @param timeout Maximum time to wait until data is sent
 * @param sent_len Pointer to variable where to store the actual number of bytes
 *        sent. Can be set to NULL if the caller does not need this information.
 * @return 0 on success, -errno on failure
 */
int zsock_sendmsg_all(int sock, const struct net_msghdr *msg, int flags,
		      k_timeout_t timeout, size_t *sent_len);

/**
 * @name Socket level options (ZSOCK_SOL_SOCKET)
 * @{
 */
/** Socket-level option */
#define ZSOCK_SOL_SOCKET 1

/* Socket options for SOL_SOCKET level */

/** Recording debugging information (ignored, for compatibility) */
#define ZSOCK_SO_DEBUG 1
/** address reuse */
#define ZSOCK_SO_REUSEADDR 2
/** Type of the socket */
#define ZSOCK_SO_TYPE 3
/** Async error */
#define ZSOCK_SO_ERROR 4
/** Bypass normal routing and send directly to host (ignored, for compatibility) */
#define ZSOCK_SO_DONTROUTE 5
/**
 * Permit sending to a broadcast address. In the native stack, sending or
 * connecting to an IPv4 broadcast address fails with EACCES while the flag is
 * cleared. A new socket starts with the flag set, unless
 * @kconfig{CONFIG_NET_INITIAL_SO_BROADCAST} is disabled. Offloaded sockets
 * may start with the flag cleared.
 */
#define ZSOCK_SO_BROADCAST 6

/** Size of socket send buffer */
#define ZSOCK_SO_SNDBUF 7
/** Size of socket recv buffer */
#define ZSOCK_SO_RCVBUF 8

/** Enable sending keep-alive messages on connections */
#define ZSOCK_SO_KEEPALIVE 9
/** Place out-of-band data into receive stream (ignored, for compatibility) */
#define ZSOCK_SO_OOBINLINE 10
/** Socket priority */
#define ZSOCK_SO_PRIORITY 12
/** Socket lingers on close. Takes a struct net_linger as argument. */
#define ZSOCK_SO_LINGER 13
/** Allow multiple sockets to reuse a single port */
#define ZSOCK_SO_REUSEPORT 15

/** Receive low watermark (ignored, for compatibility) */
#define ZSOCK_SO_RCVLOWAT 18
/** Send low watermark (ignored, for compatibility) */
#define ZSOCK_SO_SNDLOWAT 19

/**
 * Receive timeout
 * Applies to receive functions like recv(), but not to connect()
 */
#define ZSOCK_SO_RCVTIMEO 20
/** Send timeout */
#define ZSOCK_SO_SNDTIMEO 21

/** Bind a socket to an interface */
#define ZSOCK_SO_BINDTODEVICE	25

/** Socket accepts incoming connections (ignored, for compatibility) */
#define ZSOCK_SO_ACCEPTCONN 30

/** Timestamp TX RX or both packets. Supports multiple timestamp sources. */
#define ZSOCK_SO_TIMESTAMPING 37

/** Protocol used with the socket */
#define ZSOCK_SO_PROTOCOL 38

/** Domain used with SOCKET */
#define ZSOCK_SO_DOMAIN 39

/** Enable SOCKS5 for Socket */
#define ZSOCK_SO_SOCKS5 60

/** Socket TX time (when the data should be sent) */
#define ZSOCK_SO_TXTIME 61
/** Socket TX time (same as SO_TXTIME) */
#define ZSOCK_SCM_TXTIME ZSOCK_SO_TXTIME

/** Allow zero-copy sends with ZSOCK_MSG_ZEROCOPY on the socket (int, 0 or 1).
 *  Their completions are read from the error queue with ZSOCK_MSG_ERRQUEUE.
 *  TCP, UDP and packet sockets take it. The value differs from Linux, where
 *  it is 60.
 */
#define ZSOCK_SO_ZEROCOPY 1000

/** Timestamp generation flags */

/** Request RX timestamps generated by network adapter. */
#define ZSOCK_SOF_TIMESTAMPING_RX_HARDWARE BIT(0)
/**
 * Request TX timestamps generated by network adapter.
 * This can be enabled via socket option or control messages.
 */
#define ZSOCK_SOF_TIMESTAMPING_TX_HARDWARE BIT(1)

/** */

/** @} */

/**
 * @name TCP level options (NET_IPPROTO_TCP)
 * @{
 */
/* Socket options for NET_IPPROTO_TCP level */
/** Disable TCP buffering (ignored, for compatibility) */
#define ZSOCK_TCP_NODELAY 1
/** Start keepalives after this period (seconds) */
#define ZSOCK_TCP_KEEPIDLE 2
/** Interval between keepalives (seconds) */
#define ZSOCK_TCP_KEEPINTVL 3
/** Number of keepalives before dropping connection */
#define ZSOCK_TCP_KEEPCNT 4
/**
 * ACK received data with PSH set immediately (1, the default), or delay the
 * ACK like for other data (0), so that a reply sent within the delay carries
 * it. Unlike Linux, the setting stays until it is changed again. Turning it
 * on sends a pending delayed ACK at once.
 */
#define ZSOCK_TCP_QUICKACK 12

/** @} */

/**
 * @name UDP level options (NET_IPPROTO_UDP)
 * @{
 */
/* Socket options for NET_IPPROTO_UDP level */

/** Enable/disable all UDP options (int boolean), these are from @rfc{9868} */
#define ZSOCK_UDP_OPT      1
/** Enable/disable UDP OCS (int boolean) */
#define ZSOCK_UDP_OPT_OCS  2
/** Enable/disable UDP APC option (int boolean) */
#define ZSOCK_UDP_OPT_APC  3
/** Enable/disable UDP fragmentation option (int boolean) */
#define ZSOCK_UDP_OPT_FRAG 4
/** Set/get UDP MDS option value (uint16_t) */
#define ZSOCK_UDP_OPT_MDS  5
/** Set/get UDP MRDS option value (struct net_udp_opt_mrds) */
#define ZSOCK_UDP_OPT_MRDS 6
/** Enable/disable UDP REQ option (int boolean) */
#define ZSOCK_UDP_OPT_REQ  7
/** Enable/disable UDP RES option (int boolean) */
#define ZSOCK_UDP_OPT_RES  8
/** Enable/disable UDP TIME option (int boolean) */
#define ZSOCK_UDP_OPT_TIME 9
/** Enable/disable UDP AUTH option (int boolean) */
#define ZSOCK_UDP_OPT_AUTH 10
/** Enable/disable UDP EXP option (int boolean) */
#define ZSOCK_UDP_OPT_EXP  11
/** Enable/disable UDP UCMP option (int boolean) */
#define ZSOCK_UDP_OPT_UCMP 12
/** Enable/disable UDP UENC option (int boolean) */
#define ZSOCK_UDP_OPT_UENC 13
/** Enable/disable UDP UEXP option (int boolean) */
#define ZSOCK_UDP_OPT_UEXP 14
/** Enable/disable DPLPMTUD over UDP options, @rfc{9869} (int boolean) */
#define ZSOCK_UDP_OPT_DPLPMTUD 15
/** Let the application echo REQ->RES itself instead of the stack (int boolean) */
#define ZSOCK_UDP_OPT_DPLPMTUD_APP_RESPOND 16
/**
 * Send each buffer as a series of UDP datagrams with this many payload bytes,
 * the last one possibly shorter (int, 0 = off). Also a control message type
 * with a uint16_t value that applies to one sendmsg() call.
 */
#define ZSOCK_UDP_SEGMENT 103

/** cmsg types for IPPROTO_UDP level in ancillary data */
#define ZSOCK_UDP_OPT_CMSG_APC    1  /**< uint32_t CRC32c */
#define ZSOCK_UDP_OPT_CMSG_MDS    2  /**< uint16_t peer MDS */
#define ZSOCK_UDP_OPT_CMSG_MRDS   3  /**< struct net_udp_opt_mrds */
#define ZSOCK_UDP_OPT_CMSG_REQ    4  /**< uint32_t echo request token */
#define ZSOCK_UDP_OPT_CMSG_RES    5  /**< uint32_t echo response token */
#define ZSOCK_UDP_OPT_CMSG_TIME   6  /**< struct net_udp_opt_time */

/** @} */

/**
 * @defgroup ipv4_socket_options Socket options for IPv4
 * @ingroup bsd_sockets
 * @{
 */

/**
 * @name IPv4 level options (NET_IPPROTO_IP)
 * @{
 */

/* Socket options for NET_IPPROTO_IP level */
/** Set or receive the Type-Of-Service value for an outgoing packet. */
#define ZSOCK_IP_TOS 1

/** Set or receive the Time-To-Live value for an outgoing packet. */
#define ZSOCK_IP_TTL 2

/** Pass an IP_PKTINFO ancillary message that contains a
 *  pktinfo structure that supplies some information about the
 *  incoming packet.
 */
#define ZSOCK_IP_PKTINFO 8

/** Type of the ancillary message of an IPv4 socket that carries a
 *  notification from the error queue, a struct net_sock_extended_err
 *  followed by a struct net_sockaddr_in. Only used in received
 *  ancillary data.
 */
#define ZSOCK_IP_RECVERR 11

/** Pass an IP_RECVTTL ancillary message that contains information
 *  about the time to live of the incoming packet.
 */
#define ZSOCK_IP_RECVTTL 12

/** Retrieve the current known path MTU of the current socket. Returns an
 *  integer. ZSOCK_IP_MTU is valid only for getsockopt and can be employed only when
 *  the socket has been connected.
 */
#define ZSOCK_IP_MTU 14

/** Disable local IPv4 fragmentation for this socket.
 *
 *  Takes an integer boolean (0 = allow fragmentation, non-zero = disable).
 *  When enabled, datagrams larger than the interface MTU are rejected locally
 *  with errno set to ``EMSGSIZE`` instead of being fragmented. For IPv4 this also
 *  sets the Don't Fragment (DF) bit in the IP header.
 *
 *  Valid for ``setsockopt()`` and ``getsockopt()`` at the ``NET_IPPROTO_IP``
 *  level.
 *
 *  This option may also be passed as ancillary data in sendmsg() to override
 *  fragmentation handling for a single datagram.
 */
#define ZSOCK_IP_DONTFRAG 15

/** Set IPv4 multicast datagram network interface. */
#define ZSOCK_IP_MULTICAST_IF 32
/** Set IPv4 multicast TTL value. */
#define ZSOCK_IP_MULTICAST_TTL 33
/** Set IPv4 multicast loop value. */
#define ZSOCK_IP_MULTICAST_LOOP 34
/** Join IPv4 multicast group. */
#define ZSOCK_IP_ADD_MEMBERSHIP 35
/** Leave IPv4 multicast group. */
#define ZSOCK_IP_DROP_MEMBERSHIP 36

/** Clamp down the global port range for a given socket */
#define ZSOCK_IP_LOCAL_PORT_RANGE 51

/** @} */ /* for @name */
/** @} */ /* for @defgroup */

/**
 * @defgroup ipv6_socket_options Socket options for IPv6
 * @ingroup bsd_sockets
 * @{
 */
/**
 * @name IPv6 level options (NET_IPPROTO_IPV6)
 * @{
 */
/* Socket options for NET_IPPROTO_IPV6 level */
/** Set the unicast hop limit for the socket. */
#define ZSOCK_IPV6_UNICAST_HOPS	16

/** Set multicast output network interface index for the socket. */
#define ZSOCK_IPV6_MULTICAST_IF       17

/** Set the multicast hop limit for the socket. */
#define ZSOCK_IPV6_MULTICAST_HOPS 18

/** Set the multicast loop bit for the socket. */
#define ZSOCK_IPV6_MULTICAST_LOOP 19

/** Join IPv6 multicast group. */
#define ZSOCK_IPV6_ADD_MEMBERSHIP 20

/** Leave IPv6 multicast group. */
#define ZSOCK_IPV6_DROP_MEMBERSHIP 21

/** Join IPv6 multicast group. */
#define ZSOCK_IPV6_JOIN_GROUP ZSOCK_IPV6_ADD_MEMBERSHIP

/** Leave IPv6 multicast group. */
#define ZSOCK_IPV6_LEAVE_GROUP ZSOCK_IPV6_DROP_MEMBERSHIP

/** For getsockopt(), retrieve the current known IPv6 path MTU of the given socket.
 * Valid only when the socket has been connected.
 * For setsockopt(), set the MTU to be used for the socket. The MTU is limited by
 * the device MTU or the path MTU when path MTU discovery is enabled.
 */
#define ZSOCK_IPV6_MTU 24

/** Disable local IPv6 fragmentation for this socket.
 *
 *  Takes an integer boolean (0 = allow fragmentation, non-zero = disable).
 *  When enabled, datagrams larger than the interface MTU are rejected locally
 *  with errno set to ``EMSGSIZE`` instead of being fragmented by the stack.
 *
 *  Valid for ``setsockopt()`` and ``getsockopt()`` at the ``NET_IPPROTO_IPV6``
 *  level.
 *
 *  This option may also be passed as ancillary data in sendmsg() to override
 *  fragmentation handling for a single datagram.
 */
#define ZSOCK_IPV6_DONTFRAG 62

/** Don't support IPv4 access */
#define ZSOCK_IPV6_V6ONLY 26

/** Type of the ancillary message of an IPv6 socket that carries a
 *  notification from the error queue, a struct net_sock_extended_err
 *  followed by a struct net_sockaddr_in6. Only used in received
 *  ancillary data.
 */
#define ZSOCK_IPV6_RECVERR 25

/** Pass an IPV6_RECVPKTINFO ancillary message that contains a
 *  in6_pktinfo structure that supplies some information about the
 *  incoming packet. See @rfc{3542}.
 */
#define ZSOCK_IPV6_RECVPKTINFO 49

/** Option which returns an in6_pktinfo structure in ancillary data */
#define ZSOCK_IPV6_PKTINFO 50

/** Pass an IPV6_RECVHOPLIMIT ancillary message that contains information
 *  about the hop limit of the incoming packet. See @rfc{3542}.
 */
#define ZSOCK_IPV6_RECVHOPLIMIT 51

/** Set or receive the hoplimit value for an outgoing packet. */
#define ZSOCK_IPV6_HOPLIMIT 52

/** @rfc{5014}: Source address selection. */
#define ZSOCK_IPV6_ADDR_PREFERENCES   72

/** Prefer temporary address as source. */
#define ZSOCK_IPV6_PREFER_SRC_TMP             0x0001
/** Prefer public address as source. */
#define ZSOCK_IPV6_PREFER_SRC_PUBLIC          0x0002
/** Either public or temporary address is selected as a default source
 *  depending on the output interface configuration (this is the default value).
 *  This is Linux specific option not found in the RFC.
 */
#define ZSOCK_IPV6_PREFER_SRC_PUBTMP_DEFAULT  0x0100
/** Prefer Care-of address as source. Ignored in Zephyr. */
#define ZSOCK_IPV6_PREFER_SRC_COA             0x0004
/** Prefer Home address as source. Ignored in Zephyr. */
#define ZSOCK_IPV6_PREFER_SRC_HOME            0x0400
/** Prefer CGA (Cryptographically Generated Address) address as source. Ignored in Zephyr. */
#define ZSOCK_IPV6_PREFER_SRC_CGA             0x0008
/** Prefer non-CGA address as source. Ignored in Zephyr. */
#define ZSOCK_IPV6_PREFER_SRC_NONCGA          0x0800

/** Set or receive the traffic class value for an outgoing packet. */
#define ZSOCK_IPV6_TCLASS 67
/** @} */ /* for @name */
/** @} */ /* for @defgroup */

/**
 * @name Backlog size for listen()
 * @{
 */
/** listen: The maximum backlog queue length */
#define ZSOCK_SOMAXCONN 128
/** @} */

/**
 * @name Macros for checking special IPv6 addresses.
 * @{
 */
/** Check unspecified IPv6 address. */
#define ZSOCK_IN6_IS_ADDR_UNSPECIFIED(addr) \
	net_ipv6_addr_cmp(net_ipv6_unspecified_address(), addr)

/** Check loopback IPv6 address. */
#define ZSOCK_IN6_IS_ADDR_LOOPBACK(addr) net_ipv6_is_addr_loopback(addr)

/** Check IPv6 multicast address */
#define ZSOCK_IN6_IS_ADDR_MULTICAST(addr) net_ipv6_is_addr_mcast(addr)

/** Check IPv6 link local address */
#define ZSOCK_IN6_IS_ADDR_LINKLOCAL(addr) net_ipv6_is_ll_addr(addr)

/** Check IPv6 site local address */
#define ZSOCK_IN6_IS_ADDR_SITELOCAL(addr) net_ipv6_is_sl_addr(addr)

/** Check IPv6 v4 mapped address */
#define ZSOCK_IN6_IS_ADDR_V4MAPPED(addr) net_ipv6_addr_is_v4_mapped(addr)

/** Check IPv6 multicast global address */
#define ZSOCK_IN6_IS_ADDR_MC_GLOBAL(addr) net_ipv6_is_addr_mcast_global(addr)

/** Check IPv6 multicast node local address */
#define ZSOCK_IN6_IS_ADDR_MC_NODELOCAL(addr) net_ipv6_is_addr_mcast_iface(addr)

/** Check IPv6 multicast link local address */
#define ZSOCK_IN6_IS_ADDR_MC_LINKLOCAL(addr) net_ipv6_is_addr_mcast_link(addr)

/** Check IPv6 multicast site local address */
#define ZSOCK_IN6_IS_ADDR_MC_SITELOCAL(addr) net_ipv6_is_addr_mcast_site(addr)

/** Check IPv6 multicast organization local address */
#define ZSOCK_IN6_IS_ADDR_MC_ORGLOCAL(addr) net_ipv6_is_addr_mcast_org(addr)

/** @} */

/**
 * @defgroup packet_socket_options Socket options for packet socket
 * @ingroup bsd_sockets
 * @{
 */

/**
 * @name Socket level options (ZSOCK_SOL_PACKET)
 * @{
 */

/** Packet socket-level option */
#define ZSOCK_SOL_PACKET 263

/** Add multicast group membership to a packet socket. */
#define ZSOCK_PACKET_ADD_MEMBERSHIP           1

/** Drop multicast group membership from a packet socket. */
#define ZSOCK_PACKET_DROP_MEMBERSHIP          2

/** Type of the ancillary message of a packet socket that carries a
 *  notification from the error queue, a struct net_sock_extended_err.
 *  The name is the one Linux uses for its packet socket error queue.
 */
#define ZSOCK_PACKET_TX_TIMESTAMP             16

/** @} */ /* for @name */
/** @} */ /* for @defgroup */

/** @cond INTERNAL_HIDDEN */
/**
 * @brief Registration information for a given BSD socket family.
 */
struct net_socket_register {
	int family;
	bool is_offloaded;
	bool (*is_supported)(int family, int type, int proto);
	int (*handler)(int family, int type, int proto);
#if defined(CONFIG_NET_SOCKETS_OBJ_CORE)
	/* Store also the name of the socket type in order to be able to
	 * print it later.
	 */
	const char * const name;
#endif
};

#define NET_SOCKET_DEFAULT_PRIO CONFIG_NET_SOCKETS_PRIORITY_DEFAULT

#define NET_SOCKET_GET_NAME(socket_name, prio)	\
	__net_socket_register_##prio##_##socket_name

#if defined(CONFIG_NET_SOCKETS_OBJ_CORE)
#define K_OBJ_TYPE_SOCK  K_OBJ_TYPE_ID_GEN("SOCK")

#define NET_SOCKET_REGISTER_NAME(_name)		\
	.name = STRINGIFY(_name),
#else
#define NET_SOCKET_REGISTER_NAME(_name)
#endif

#define _NET_SOCKET_REGISTER(socket_name, prio, _family, _is_supported, _handler, _is_offloaded) \
	static const STRUCT_SECTION_ITERABLE(net_socket_register,	\
			NET_SOCKET_GET_NAME(socket_name, prio)) = {	\
		.family = _family,					\
		.is_offloaded = _is_offloaded,				\
		.is_supported = _is_supported,				\
		.handler = _handler,					\
		NET_SOCKET_REGISTER_NAME(socket_name)			\
	}

#define NET_SOCKET_REGISTER(socket_name, prio, _family, _is_supported, _handler) \
	_NET_SOCKET_REGISTER(socket_name, prio, _family, _is_supported, _handler, false)

#define NET_SOCKET_OFFLOAD_REGISTER(socket_name, prio, _family, _is_supported, _handler) \
	_NET_SOCKET_REGISTER(socket_name, prio, _family, _is_supported, _handler, true)

struct socket_op_vtable {
	struct fd_op_vtable fd_vtable;
	int (*shutdown)(void *obj, int how);
	int (*bind)(void *obj, const struct net_sockaddr *addr, net_socklen_t addrlen);
	int (*connect)(void *obj, const struct net_sockaddr *addr,
		       net_socklen_t addrlen);
	int (*listen)(void *obj, int backlog);
	int (*accept)(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen);
	ssize_t (*sendto)(void *obj, const void *buf, size_t len, int flags,
			  const struct net_sockaddr *dest_addr, net_socklen_t addrlen);
	ssize_t (*recvfrom)(void *obj, void *buf, size_t max_len, int flags,
			    struct net_sockaddr *src_addr, net_socklen_t *addrlen);
	int (*getsockopt)(void *obj, int level, int optname,
			  void *optval, net_socklen_t *optlen);
	int (*setsockopt)(void *obj, int level, int optname,
			  const void *optval, net_socklen_t optlen);
	ssize_t (*sendmsg)(void *obj, const struct net_msghdr *msg, int flags);
	ssize_t (*recvmsg)(void *obj, struct net_msghdr *msg, int flags);
	int (*getpeername)(void *obj, struct net_sockaddr *addr,
			   net_socklen_t *addrlen);
	int (*getsockname)(void *obj, struct net_sockaddr *addr,
			   net_socklen_t *addrlen);
};

/** @endcond */

#ifdef __cplusplus
}
#endif

#include <zephyr/syscalls/socket.h>

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_NET_SOCKET_H_ */
